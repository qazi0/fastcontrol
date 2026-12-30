#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <Vision/Vision.h>

#include "screen/fc_gui.h"
#include "screen/md_host.h"
#include "md_platform_internal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/* =========================================================================
 * ARC-Safe ScreenCaptureKit Async Completion Boxes
 * ========================================================================= */

@interface FcGuiScContentBox : NSObject {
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

@implementation FcGuiScContentBox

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

@interface FcGuiScImageBox : NSObject {
@public
    dispatch_semaphore_t _sem;
    CGImageRef _image;
    NSError *_error;
    BOOL _timedOut;
}
- (instancetype)init;
- (void)completeWithImage:(CGImageRef)img error:(NSError *)err;
- (BOOL)waitSeconds:(int64_t)seconds
           outImage:(CGImageRef *)outImg
           outError:(NSError * __autoreleasing *)outErr;
@end

@implementation FcGuiScImageBox

- (instancetype)init {
    self = [super init];
    if (self) {
        _sem = dispatch_semaphore_create(0);
        _image = NULL;
        _error = nil;
        _timedOut = NO;
    }
    return self;
}

- (void)dealloc {
    if (_image) {
        CGImageRelease(_image);
        _image = NULL;
    }
}

- (void)completeWithImage:(CGImageRef)img error:(NSError *)err {
    @synchronized(self) {
        if (!_timedOut) {
            if (_image) {
                CGImageRelease(_image);
                _image = NULL;
            }
            if (img) {
                _image = CGImageRetain(img);
            }
            _error = err;
        }
    }
    dispatch_semaphore_signal(_sem);
}

- (BOOL)waitSeconds:(int64_t)seconds
           outImage:(CGImageRef *)outImg
           outError:(NSError * __autoreleasing *)outErr {
    dispatch_time_t dl = dispatch_time(DISPATCH_TIME_NOW, seconds * NSEC_PER_SEC);
    long rc = dispatch_semaphore_wait(_sem, dl);
    @synchronized(self) {
        if (rc != 0) {
            _timedOut = YES;
            if (outImg) {
                *outImg = NULL;
            }
            if (outErr) {
                *outErr = nil;
            }
            return NO;
        }
        if (outImg) {
            *outImg = _image ? CGImageRetain(_image) : NULL;
        }
        if (outErr) {
            *outErr = _error;
        }
        return YES;
    }
}

@end

/* =========================================================================
 * Internal State, Locks, And String Helpers
 * ========================================================================= */

static pthread_mutex_t g_gui_input_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_gui_held_buttons = 0u;

static pthread_mutex_t g_gui_paste_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t g_web_ax_lock = PTHREAD_MUTEX_INITIALIZER;
static std::unordered_set<pid_t> g_web_ax_pids;

static void gui_copy_cstr(char *dst, size_t dst_cap, const char *src) {
    if (!dst || dst_cap == 0u) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = std::strlen(src);
    if (n >= dst_cap) {
        n = dst_cap - 1u;
    }
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

static void gui_copy_nsstring(char *dst, size_t dst_cap, NSString *str) {
    if (!dst || dst_cap == 0u) {
        return;
    }
    if (!str) {
        dst[0] = '\0';
        return;
    }
    const char *utf8 = str.UTF8String;
    gui_copy_cstr(dst, dst_cap, utf8 ? utf8 : "");
}

static bool gui_equals_ci(const char *a, const char *b) {
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        if (std::tolower((unsigned char)*a) != std::tolower((unsigned char)*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return (*a == '\0' && *b == '\0');
}

static bool gui_contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || *needle == '\0') {
        return false;
    }
    size_t hlen = std::strlen(haystack);
    size_t nlen = std::strlen(needle);
    if (nlen > hlen) {
        return false;
    }
    for (size_t i = 0u; i + nlen <= hlen; ++i) {
        bool match = true;
        for (size_t j = 0u; j < nlen; ++j) {
            if (std::tolower((unsigned char)haystack[i + j]) !=
                std::tolower((unsigned char)needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

static uint64_t gui_now_epoch_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
    }
    return md_now_unix_s() * 1000u;
}

static void gui_sleep_ms(uint32_t ms) {
    if (ms == 0u) {
        return;
    }
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    nanosleep(&ts, NULL);
}

static FcGuiStatus gui_md_status(MdStatus st) {
    switch (st) {
        case MD_OK:               return FC_GUI_OK;
        case MD_ERR_INVALID_ARG:  return FC_GUI_ERR_INVALID;
        case MD_ERR_NOMEM:        return FC_GUI_ERR_NOMEM;
        case MD_ERR_PERMISSION:   return FC_GUI_ERR_PERM_AX;
        case MD_ERR_TIMEOUT:      return FC_GUI_ERR_TIMEOUT;
        case MD_ERR_UNSUPPORTED:  return FC_GUI_ERR_UNSUPPORTED;
        case MD_ERR_BUSY:         return FC_GUI_ERR_BUSY;
        default:                  return FC_GUI_ERR_IO;
    }
}

static uint8_t gui_resolve_mods(uint8_t mods) {
    uint8_t out = (uint8_t)(mods & (MD_MOD_SHIFT | MD_MOD_CTRL | MD_MOD_OPT | MD_MOD_CMD | MD_MOD_FN));
    if ((mods & FC_MOD_PRIMARY) != 0u) {
        out |= MD_MOD_CMD;
    }
    return out;
}

static CGEventFlags gui_mods_to_cg_flags(uint8_t mods) {
    uint8_t resolved = gui_resolve_mods(mods);
    CGEventFlags flags = 0;
    if ((resolved & MD_MOD_SHIFT) != 0u) flags |= kCGEventFlagMaskShift;
    if ((resolved & MD_MOD_CTRL) != 0u)  flags |= kCGEventFlagMaskControl;
    if ((resolved & MD_MOD_OPT) != 0u)   flags |= kCGEventFlagMaskAlternate;
    if ((resolved & MD_MOD_CMD) != 0u)   flags |= kCGEventFlagMaskCommand;
    if ((resolved & MD_MOD_FN) != 0u)    flags |= kCGEventFlagMaskSecondaryFn;
    return flags;
}

static uint32_t gui_button_mask(uint8_t button) {
    switch (button) {
        case MD_BTN_LEFT:   return (1u << 0);
        case MD_BTN_RIGHT:  return (1u << 1);
        case MD_BTN_MIDDLE: return (1u << 2);
        default:            return 0u;
    }
}

/* =========================================================================
 * App Classification And Security / Redaction Guards
 * ========================================================================= */

static bool gui_is_excluded_system_owner(const char *app_name) {
    static const char *const kExcluded[] = {
        "Window Server", "Dock", "Control Center", "Notification Center",
        "Spotlight", "Wallpaper", "SystemUIServer", "FastControl", "fastcontrol"
    };
    for (size_t i = 0u; i < sizeof(kExcluded) / sizeof(kExcluded[0]); ++i) {
        if (gui_equals_ci(app_name, kExcluded[i])) {
            return true;
        }
    }
    return false;
}

static bool gui_is_system_modal_owner(const char *app_name, const char *bundle_id) {
    static const char *const kModalApps[] = {
        "SecurityAgent", "UserNotificationCenter", "CoreServicesUIAgent",
        "LocalAuthenticationUIAgent"
    };
    for (size_t i = 0u; i < sizeof(kModalApps) / sizeof(kModalApps[0]); ++i) {
        if (gui_equals_ci(app_name, kModalApps[i])) {
            return true;
        }
    }
    if (bundle_id && bundle_id[0] != '\0') {
        if (gui_equals_ci(bundle_id, "com.apple.SecurityAgent") ||
            gui_equals_ci(bundle_id, "com.apple.UserNotificationCenter") ||
            gui_equals_ci(bundle_id, "com.apple.coreservices.uiagent") ||
            gui_equals_ci(bundle_id, "com.apple.LocalAuthenticationUIAgent")) {
            return true;
        }
    }
    return false;
}

static bool gui_is_secure_app(const char *app_name, const char *bundle_id) {
    static const char *const kSecureNames[] = {
        "SecurityAgent", "Keychain Access", "Passwords",
        "1Password", "Bitwarden", "KeePassXC",
        "LocalAuthenticationUIAgent", "Dashlane", "LastPass",
        "Proton Pass", "Enpass"
    };
    for (size_t i = 0u; i < sizeof(kSecureNames) / sizeof(kSecureNames[0]); ++i) {
        if (gui_equals_ci(app_name, kSecureNames[i]) ||
            gui_contains_ci(app_name, kSecureNames[i])) {
            return true;
        }
    }
    if (bundle_id && bundle_id[0] != '\0') {
        static const char *const kSecureBundles[] = {
            "com.apple.SecurityAgent",
            "com.apple.keychainaccess",
            "com.apple.Passwords",
            "com.apple.LocalAuthenticationUIAgent",
            "com.1password",
            "com.agilebits",
            "com.bitwarden",
            "org.keepassxc",
            "com.dashlane",
            "com.lastpass",
            "ch.protonmail.pass"
        };
        for (size_t i = 0u; i < sizeof(kSecureBundles) / sizeof(kSecureBundles[0]); ++i) {
            if (gui_contains_ci(bundle_id, kSecureBundles[i])) {
                return true;
            }
        }
    }
    return false;
}

static bool gui_is_coding_app(const char *app_name, const char *bundle_id) {
    static const char *const kCodingApps[] = {
        "Antigravity", "Cursor", "Ghostty", "iTerm2", "iTerm", "Terminal",
        "Warp", "Visual Studio Code", "Code", "VSCodium", "Xcode", "Claude",
        "Slack", "Google Chrome", "Chrome", "Safari", "Arc", "Firefox",
        "Zed", "WezTerm", "Alacritty", "kitty", "Linear"
    };
    for (size_t i = 0u; i < sizeof(kCodingApps) / sizeof(kCodingApps[0]); ++i) {
        if (gui_equals_ci(app_name, kCodingApps[i])) {
            return true;
        }
    }
    if (gui_contains_ci(app_name, "Antigravity") ||
        gui_contains_ci(app_name, "Cursor") ||
        gui_contains_ci(app_name, "Code") ||
        gui_contains_ci(app_name, "Terminal") ||
        gui_contains_ci(app_name, "Claude")) {
        return true;
    }
    if (bundle_id && bundle_id[0] != '\0') {
        if (gui_contains_ci(bundle_id, "com.microsoft.VSCode") ||
            gui_contains_ci(bundle_id, "com.todesktop.") ||
            gui_contains_ci(bundle_id, "com.apple.dt.Xcode") ||
            gui_contains_ci(bundle_id, "com.googlecode.iterm2") ||
            gui_contains_ci(bundle_id, "com.apple.Terminal") ||
            gui_contains_ci(bundle_id, "com.mitchellh.ghostty") ||
            gui_contains_ci(bundle_id, "dev.zed.Zed")) {
            return true;
        }
    }
    return false;
}

static bool gui_is_web_ax_candidate_app(const char *app_name, const char *bundle_id) {
    static const char *const kWebNames[] = {
        "Google Chrome", "Chrome", "Chromium", "Brave", "Arc", "Microsoft Edge",
        "Vivaldi", "Opera", "Safari", "Electron", "Visual Studio Code", "Code",
        "VSCodium", "Cursor", "Antigravity", "Slack", "Discord", "Notion",
        "Linear", "Obsidian", "Figma", "Spotify", "Claude", "Postman", "WhatsApp"
    };
    for (size_t i = 0u; i < sizeof(kWebNames) / sizeof(kWebNames[0]); ++i) {
        if (gui_equals_ci(app_name, kWebNames[i]) ||
            gui_contains_ci(app_name, kWebNames[i])) {
            return true;
        }
    }
    if (bundle_id && bundle_id[0] != '\0') {
        static const char *const kWebBundles[] = {
            "com.google.Chrome",
            "org.chromium",
            "com.brave.Browser",
            "company.thebrowser.Browser",
            "com.microsoft.edgemac",
            "com.apple.Safari",
            "com.microsoft.VSCode",
            "com.todesktop.",
            "com.tinyspeck.slackmacgap",
            "com.hnc.Discord",
            "notion.id",
            "com.linear",
            "md.obsidian",
            "com.figma.Desktop",
            "com.anthropic.claudefordesktop",
            "com.github.Electron"
        };
        for (size_t i = 0u; i < sizeof(kWebBundles) / sizeof(kWebBundles[0]); ++i) {
            if (gui_contains_ci(bundle_id, kWebBundles[i])) {
                return true;
            }
        }
    }
    return false;
}

static void gui_lookup_app_meta(pid_t pid,
                                char *out_name,
                                size_t name_cap,
                                char *out_bundle,
                                size_t bundle_cap) {
    if (out_name && name_cap > 0u) out_name[0] = '\0';
    if (out_bundle && bundle_cap > 0u) out_bundle[0] = '\0';
    if (pid <= 0) {
        return;
    }
    @autoreleasepool {
        NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
        if (app != nil) {
            if (out_name && name_cap > 0u && app.localizedName != nil) {
                gui_copy_nsstring(out_name, name_cap, app.localizedName);
            }
            if (out_bundle && bundle_cap > 0u) {
                if (app.bundleIdentifier != nil && app.bundleIdentifier.length > 0u) {
                    gui_copy_nsstring(out_bundle, bundle_cap, app.bundleIdentifier);
                } else if (app.executableURL != nil && app.executableURL.lastPathComponent != nil) {
                    gui_copy_nsstring(out_bundle, bundle_cap, app.executableURL.lastPathComponent);
                }
            }
        }
    }
}

/* =========================================================================
 * Basic Capabilities, Permissions, Cursor, And Display Enumeration
 * ========================================================================= */

bool fc_gui_platform_available(void) {
    return true;
}

const char *fc_gui_platform_coord_space_name(void) {
    return "macos_points";
}

void fc_gui_platform_get_permissions(bool *out_screen, bool *out_ax) {
    if (out_screen) {
        *out_screen = CGPreflightScreenCaptureAccess() ? true : false;
    }
    if (out_ax) {
        *out_ax = AXIsProcessTrusted() ? true : false;
    }
}

bool fc_gui_platform_get_cursor_host(double *out_x, double *out_y) {
    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) {
        return false;
    }
    CGPoint pt = CGEventGetLocation(ev);
    CFRelease(ev);
    if (out_x) {
        *out_x = (double)pt.x;
    }
    if (out_y) {
        *out_y = (double)pt.y;
    }
    return true;
}

static void gui_display_backing_metrics(CGDirectDisplayID did,
                                        CGRect bounds,
                                        NSScreen *matched_screen,
                                        uint32_t *out_bw,
                                        uint32_t *out_bh,
                                        double *out_scale) {
    double scale = 1.0;
    if (matched_screen != nil && matched_screen.backingScaleFactor > 0.0) {
        scale = (double)matched_screen.backingScaleFactor;
    }
    uint32_t bw = (uint32_t)std::max<long long>(1LL, std::llround(bounds.size.width * scale));
    uint32_t bh = (uint32_t)std::max<long long>(1LL, std::llround(bounds.size.height * scale));

    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
    if (mode) {
        size_t pw = CGDisplayModeGetPixelWidth(mode);
        size_t ph = CGDisplayModeGetPixelHeight(mode);
        CGDisplayModeRelease(mode);
        if (pw > 0u && ph > 0u) {
            bw = (uint32_t)pw;
            bh = (uint32_t)ph;
            if (bounds.size.width > 0.0) {
                scale = (double)pw / (double)bounds.size.width;
            }
        }
    }

    if (out_bw) *out_bw = bw;
    if (out_bh) *out_bh = bh;
    if (out_scale) *out_scale = scale;
}

FcGuiStatus fc_gui_platform_list_displays(FcGuiDisplayList *out_list) {
    if (!out_list) {
        return FC_GUI_ERR_INVALID;
    }
    std::memset(out_list, 0, sizeof(*out_list));
    gui_copy_cstr(out_list->coord_space_name, sizeof(out_list->coord_space_name), "macos_points");

    CGDirectDisplayID displays[FC_GUI_MAX_DISPLAYS];
    uint32_t count = 0u;
    if (CGGetActiveDisplayList(FC_GUI_MAX_DISPLAYS, displays, &count) != kCGErrorSuccess ||
        count == 0u) {
        displays[0] = CGMainDisplayID();
        count = 1u;
    }
    if (count > FC_GUI_MAX_DISPLAYS) {
        count = FC_GUI_MAX_DISPLAYS;
    }

    CGDirectDisplayID main_id = CGMainDisplayID();
    CGRect main_bounds = CGDisplayBounds(main_id);
    double primary_h = (main_bounds.size.height > 0.0) ? (double)main_bounds.size.height : 0.0;

    @autoreleasepool {
        NSArray<NSScreen *> *screens = [NSScreen screens];
        bool have_virtual = false;
        double vx0 = 0.0;
        double vy0 = 0.0;
        double vx1 = 0.0;
        double vy1 = 0.0;

        for (uint32_t i = 0u; i < count; ++i) {
            CGDirectDisplayID did = displays[i];
            CGRect bounds = CGDisplayBounds(did);

            NSScreen *matched_screen = nil;
            if (screens != nil) {
                for (NSScreen *scr in screens) {
                    NSNumber *num = scr.deviceDescription[@"NSScreenNumber"];
                    if (num != nil && (CGDirectDisplayID)num.unsignedIntValue == did) {
                        matched_screen = scr;
                        break;
                    }
                }
            }

            FcGuiDisplayInfo *item = &out_list->items[out_list->count++];
            std::memset(item, 0, sizeof(*item));
            item->display_id = (uint32_t)did;
            item->is_primary = (did == main_id);
            item->bounds.x = (double)bounds.origin.x;
            item->bounds.y = (double)bounds.origin.y;
            item->bounds.w = (double)bounds.size.width;
            item->bounds.h = (double)bounds.size.height;

            if (matched_screen != nil && primary_h > 0.0) {
                NSRect vf = matched_screen.visibleFrame;
                /* Convert Cocoa bottom-up visibleFrame to Quartz top-down global points. */
                item->work_area.x = (double)vf.origin.x;
                item->work_area.y = primary_h - ((double)vf.origin.y + (double)vf.size.height);
                item->work_area.w = (double)vf.size.width;
                item->work_area.h = (double)vf.size.height;
            } else {
                item->work_area = item->bounds;
            }

            gui_display_backing_metrics(did,
                                        bounds,
                                        matched_screen,
                                        &item->backing_w,
                                        &item->backing_h,
                                        &item->dpi_scale);

            if (matched_screen != nil && matched_screen.localizedName != nil &&
                matched_screen.localizedName.length > 0u) {
                gui_copy_nsstring(item->name, sizeof(item->name), matched_screen.localizedName);
            } else {
                std::snprintf(item->name,
                              sizeof(item->name),
                              item->is_primary ? "Primary Display" : "Display %u",
                              item->display_id);
            }

            double x0 = item->bounds.x;
            double y0 = item->bounds.y;
            double x1 = item->bounds.x + item->bounds.w;
            double y1 = item->bounds.y + item->bounds.h;
            if (!have_virtual) {
                vx0 = x0;
                vy0 = y0;
                vx1 = x1;
                vy1 = y1;
                have_virtual = true;
            } else {
                vx0 = std::min(vx0, x0);
                vy0 = std::min(vy0, y0);
                vx1 = std::max(vx1, x1);
                vy1 = std::max(vy1, y1);
            }
        }

        if (have_virtual) {
            out_list->virtual_bounds.x = vx0;
            out_list->virtual_bounds.y = vy0;
            out_list->virtual_bounds.w = std::max(0.0, vx1 - vx0);
            out_list->virtual_bounds.h = std::max(0.0, vy1 - vy0);
        }
    }

    return FC_GUI_OK;
}

static uint32_t gui_display_for_rect(const FcGuiDisplayList *displays, CGRect rect) {
    if (!displays || displays->count == 0u) {
        return (uint32_t)CGMainDisplayID();
    }
    double best_area = -1.0;
    uint32_t best_id = displays->items[0].display_id;
    double rx0 = (double)rect.origin.x;
    double ry0 = (double)rect.origin.y;
    double rx1 = rx0 + (double)rect.size.width;
    double ry1 = ry0 + (double)rect.size.height;

    for (uint32_t i = 0u; i < displays->count; ++i) {
        const FcGuiRect &db = displays->items[i].bounds;
        double ix0 = std::max(rx0, db.x);
        double iy0 = std::max(ry0, db.y);
        double ix1 = std::min(rx1, db.x + db.w);
        double iy1 = std::min(ry1, db.y + db.h);
        double area = (ix1 > ix0 && iy1 > iy0) ? ((ix1 - ix0) * (iy1 - iy0)) : 0.0;
        if (area > best_area) {
            best_area = area;
            best_id = displays->items[i].display_id;
        }
    }
    return best_id;
}

static double gui_scale_for_rect(const FcGuiDisplayList *displays, CGRect rect) {
    uint32_t did = gui_display_for_rect(displays, rect);
    if (displays) {
        for (uint32_t i = 0u; i < displays->count; ++i) {
            if (displays->items[i].display_id == did && displays->items[i].dpi_scale > 0.0) {
                return displays->items[i].dpi_scale;
            }
        }
    }
    return 1.0;
}

/* =========================================================================
 * Type-Safe CoreFoundation / AXUIElement Value Extractors
 * ========================================================================= */

static bool ax_val_is_error(CFTypeRef v, AXError *out_err) {
    if (!v || CFGetTypeID(v) != AXValueGetTypeID()) {
        return false;
    }
    if (AXValueGetType((AXValueRef)v) != (AXValueType)kAXValueAXErrorType) {
        return false;
    }
    AXError err = kAXErrorSuccess;
    if (AXValueGetValue((AXValueRef)v, (AXValueType)kAXValueAXErrorType, &err)) {
        if (out_err) {
            *out_err = err;
        }
        return true;
    }
    return false;
}

static bool ax_val_to_cstr(CFTypeRef v, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0u) {
        return false;
    }
    dst[0] = '\0';
    if (!v) {
        return false;
    }
    if (CFGetTypeID(v) == CFStringGetTypeID()) {
        NSString *s = (__bridge NSString *)v;
        gui_copy_nsstring(dst, dst_cap, s);
        return (dst[0] != '\0');
    }
    if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        NSNumber *n = (__bridge NSNumber *)v;
        gui_copy_nsstring(dst, dst_cap, n.stringValue);
        return (dst[0] != '\0');
    }
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
        gui_copy_cstr(dst, dst_cap, CFBooleanGetValue((CFBooleanRef)v) ? "true" : "false");
        return true;
    }
    return false;
}

static bool ax_val_to_bool(CFTypeRef v, bool *out_val) {
    if (!v || !out_val) {
        return false;
    }
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
        *out_val = CFBooleanGetValue((CFBooleanRef)v) ? true : false;
        return true;
    }
    if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        int iv = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &iv)) {
            *out_val = (iv != 0);
            return true;
        }
    }
    return false;
}

static bool ax_val_to_point(CFTypeRef v, CGPoint *out_pt) {
    if (!v || !out_pt || CFGetTypeID(v) != AXValueGetTypeID()) {
        return false;
    }
    if (AXValueGetType((AXValueRef)v) != (AXValueType)kAXValueCGPointType) {
        return false;
    }
    return AXValueGetValue((AXValueRef)v, (AXValueType)kAXValueCGPointType, out_pt) ? true : false;
}

static bool ax_val_to_size(CFTypeRef v, CGSize *out_sz) {
    if (!v || !out_sz || CFGetTypeID(v) != AXValueGetTypeID()) {
        return false;
    }
    if (AXValueGetType((AXValueRef)v) != (AXValueType)kAXValueCGSizeType) {
        return false;
    }
    return AXValueGetValue((AXValueRef)v, (AXValueType)kAXValueCGSizeType, out_sz) ? true : false;
}

static bool ax_copy_string_attr(AXUIElementRef el, CFStringRef attr, char *dst, size_t cap) {
    if (dst && cap > 0u) dst[0] = '\0';
    if (!el || !attr) return false;
    CFTypeRef v = NULL;
    if (AXUIElementCopyAttributeValue(el, attr, &v) != kAXErrorSuccess || !v) {
        return false;
    }
    bool ok = ax_val_to_cstr(v, dst, cap);
    CFRelease(v);
    return ok;
}

static bool ax_copy_bool_attr(AXUIElementRef el, CFStringRef attr, bool *out_val) {
    if (!el || !attr || !out_val) return false;
    CFTypeRef v = NULL;
    if (AXUIElementCopyAttributeValue(el, attr, &v) != kAXErrorSuccess || !v) {
        return false;
    }
    bool ok = ax_val_to_bool(v, out_val);
    CFRelease(v);
    return ok;
}

static bool ax_copy_bounds(AXUIElementRef el, FcGuiRect *out_rect) {
    if (!el || !out_rect) return false;
    CFStringRef keys[2] = { kAXPositionAttribute, kAXSizeAttribute };
    CFArrayRef attr_arr = CFArrayCreate(kCFAllocatorDefault,
                                        (const void **)keys,
                                        2,
                                        &kCFTypeArrayCallBacks);
    if (!attr_arr) return false;

    CFArrayRef vals = NULL;
    AXError err = AXUIElementCopyMultipleAttributeValues(el, attr_arr, 0, &vals);
    CFRelease(attr_arr);
    if (err != kAXErrorSuccess || !vals) {
        if (vals) CFRelease(vals);
        return false;
    }

    bool ok = false;
    if (CFArrayGetCount(vals) >= 2) {
        CGPoint p = CGPointZero;
        CGSize sz = CGSizeZero;
        if (ax_val_to_point(CFArrayGetValueAtIndex(vals, 0), &p) &&
            ax_val_to_size(CFArrayGetValueAtIndex(vals, 1), &sz)) {
            out_rect->x = (double)p.x;
            out_rect->y = (double)p.y;
            out_rect->w = (double)sz.width;
            out_rect->h = (double)sz.height;
            ok = true;
        }
    }
    CFRelease(vals);
    return ok;
}

/* =========================================================================
 * CGWindow Lookup Helpers (Zero Private SPIs)
 * ========================================================================= */

struct GuiCgWindowRecord {
    uint32_t window_id;
    int32_t pid;
    int32_t layer;
    FcGuiRect bounds;
    char app_name[64];
    char title[192];
};

static bool gui_lookup_cg_window(uint32_t window_id, GuiCgWindowRecord *out_rec) {
    if (window_id == 0u || !out_rec) {
        return false;
    }
    std::memset(out_rec, 0, sizeof(*out_rec));
    @autoreleasepool {
        CFArrayRef arr = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow,
                                                    (CGWindowID)window_id);
        if (!arr) {
            return false;
        }
        NSArray *list = CFBridgingRelease(arr);
        if (list.count == 0u) {
            return false;
        }
        NSDictionary *info = list.firstObject;
        NSNumber *pid_num = info[(id)kCGWindowOwnerPID];
        NSNumber *layer_num = info[(id)kCGWindowLayer];
        CFDictionaryRef bdict = (__bridge CFDictionaryRef)info[(id)kCGWindowBounds];
        CGRect bounds = CGRectZero;
        if (bdict) {
            CGRectMakeWithDictionaryRepresentation(bdict, &bounds);
        }
        out_rec->window_id = window_id;
        out_rec->pid = pid_num ? pid_num.intValue : 0;
        out_rec->layer = layer_num ? layer_num.intValue : 0;
        out_rec->bounds.x = (double)bounds.origin.x;
        out_rec->bounds.y = (double)bounds.origin.y;
        out_rec->bounds.w = (double)bounds.size.width;
        out_rec->bounds.h = (double)bounds.size.height;

        NSString *owner = info[(id)kCGWindowOwnerName];
        if (owner) gui_copy_nsstring(out_rec->app_name, sizeof(out_rec->app_name), owner);
        NSString *title = info[(id)kCGWindowName];
        if (title) gui_copy_nsstring(out_rec->title, sizeof(out_rec->title), title);
        return (out_rec->pid > 0);
    }
}

static uint32_t gui_match_cg_window_id(pid_t pid,
                                       const FcGuiRect *ax_bounds,
                                       const char *ax_title,
                                       bool has_point,
                                       double pt_x,
                                       double pt_y,
                                       bool allow_pid_fallback) {
    if (pid <= 0) {
        return 0u;
    }
    @autoreleasepool {
        CFArrayRef raw = CGWindowListCopyWindowInfo(
            kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
            kCGNullWindowID);
        if (!raw) {
            return 0u;
        }
        NSArray *list = CFBridgingRelease(raw);
        uint32_t title_match_wid = 0u;
        uint32_t point_match_wid = 0u;
        uint32_t first_pid_wid = 0u;

        for (NSDictionary *info in list) {
            NSNumber *pnum = info[(id)kCGWindowOwnerPID];
            if (!pnum || pnum.intValue != (int)pid) {
                continue;
            }
            NSNumber *lnum = info[(id)kCGWindowLayer];
            if (lnum && lnum.intValue != 0 && lnum.intValue != kCGModalPanelWindowLevel) {
                continue;
            }
            NSNumber *wnum = info[(id)kCGWindowNumber];
            if (!wnum) continue;
            uint32_t wid = wnum.unsignedIntValue;

            CGRect cb = CGRectZero;
            CFDictionaryRef bdict = (__bridge CFDictionaryRef)info[(id)kCGWindowBounds];
            if (!bdict || !CGRectMakeWithDictionaryRepresentation(bdict, &cb)) {
                continue;
            }
            if (cb.size.width < 16.0 || cb.size.height < 16.0) {
                continue;
            }
            if (first_pid_wid == 0u) {
                first_pid_wid = wid;
            }

            if (ax_bounds && ax_bounds->w > 1.0 && ax_bounds->h > 1.0) {
                if (std::fabs((double)cb.origin.x - ax_bounds->x) <= 6.0 &&
                    std::fabs((double)cb.origin.y - ax_bounds->y) <= 6.0 &&
                    std::fabs((double)cb.size.width - ax_bounds->w) <= 6.0 &&
                    std::fabs((double)cb.size.height - ax_bounds->h) <= 6.0) {
                    return wid;
                }
            }
            if (has_point && point_match_wid == 0u) {
                if (pt_x >= (double)cb.origin.x &&
                    pt_y >= (double)cb.origin.y &&
                    pt_x <= (double)cb.origin.x + (double)cb.size.width &&
                    pt_y <= (double)cb.origin.y + (double)cb.size.height) {
                    point_match_wid = wid;
                }
            }
            if (ax_title && ax_title[0] != '\0' && title_match_wid == 0u) {
                NSString *wtitle = info[(id)kCGWindowName];
                if (wtitle && wtitle.UTF8String && std::strcmp(wtitle.UTF8String, ax_title) == 0) {
                    title_match_wid = wid;
                }
            }
        }
        if (title_match_wid != 0u) return title_match_wid;
        if (point_match_wid != 0u) return point_match_wid;
        return allow_pid_fallback ? first_pid_wid : 0u;
    }
}

/* =========================================================================
 * Modal Detection (Sheets, AXDialog/AXSystemDialog, System Prompts)
 * ========================================================================= */

static void gui_append_modal_unique(FcGuiModalList *list, const FcGuiModalInfo &cand) {
    if (!list || list->count >= FC_GUI_MAX_MODALS) {
        return;
    }
    for (uint32_t i = 0u; i < list->count; ++i) {
        const FcGuiModalInfo &ex = list->items[i];
        if (cand.window_id != 0u && ex.window_id == cand.window_id) {
            return;
        }
        if (ex.pid == cand.pid &&
            std::fabs(ex.bounds.x - cand.bounds.x) <= 4.0 &&
            std::fabs(ex.bounds.y - cand.bounds.y) <= 4.0 &&
            std::fabs(ex.bounds.w - cand.bounds.w) <= 4.0 &&
            std::fabs(ex.bounds.h - cand.bounds.h) <= 4.0 &&
            std::strcmp(ex.kind, cand.kind) == 0) {
            return;
        }
    }
    list->items[list->count++] = cand;
}

static void gui_collect_modal_details_ax(AXUIElementRef container,
                                         bool is_secure_app,
                                         AXUIElementRef default_btn,
                                         AXUIElementRef cancel_btn,
                                         FcGuiModalInfo *modal,
                                         uint32_t depth,
                                         uint64_t deadline_us) {
    if (!container || !modal || depth > 5u || md_now_us() >= deadline_us) {
        return;
    }
    CFTypeRef children_ref = NULL;
    if (AXUIElementCopyAttributeValue(container, kAXChildrenAttribute, &children_ref) != kAXErrorSuccess ||
        !children_ref) {
        return;
    }
    if (CFGetTypeID(children_ref) != CFArrayGetTypeID()) {
        CFRelease(children_ref);
        return;
    }

    CFArrayRef children = (CFArrayRef)children_ref;
    CFIndex n = std::min<CFIndex>(CFArrayGetCount(children), 64);
    for (CFIndex i = 0; i < n; ++i) {
        if (md_now_us() >= deadline_us) {
            break;
        }
        AXUIElementRef child = (AXUIElementRef)CFArrayGetValueAtIndex(children, i);
        if (!child || CFGetTypeID(child) != AXUIElementGetTypeID()) {
            continue;
        }

        char role[48];
        char subrole[48];
        char title[128];
        role[0] = '\0';
        subrole[0] = '\0';
        title[0] = '\0';

        CFStringRef keys[3] = { kAXRoleAttribute, kAXSubroleAttribute, kAXTitleAttribute };
        CFArrayRef karr = CFArrayCreate(kCFAllocatorDefault, (const void **)keys, 3, &kCFTypeArrayCallBacks);
        CFArrayRef vals = NULL;
        if (karr) {
            if (AXUIElementCopyMultipleAttributeValues(child, karr, 0, &vals) == kAXErrorSuccess &&
                vals && CFArrayGetCount(vals) >= 3) {
                ax_val_to_cstr(CFArrayGetValueAtIndex(vals, 0), role, sizeof(role));
                ax_val_to_cstr(CFArrayGetValueAtIndex(vals, 1), subrole, sizeof(subrole));
                ax_val_to_cstr(CFArrayGetValueAtIndex(vals, 2), title, sizeof(title));
            }
            if (vals) CFRelease(vals);
            CFRelease(karr);
        }

        if (gui_equals_ci(subrole, "AXSecureTextField") || gui_contains_ci(subrole, "Secure")) {
            continue;
        }

        if (gui_equals_ci(role, "AXButton")) {
            if (modal->button_count < 8u) {
                FcGuiModalButton *btn = &modal->buttons[modal->button_count];
                std::memset(btn, 0, sizeof(*btn));
                if (title[0] == '\0') {
                    ax_copy_string_attr(child, kAXDescriptionAttribute, title, sizeof(title));
                }
                if (title[0] != '\0') {
                    gui_copy_cstr(btn->label, sizeof(btn->label), title);
                    std::snprintf(btn->ref, sizeof(btn->ref), "m%u", modal->button_count + 1u);
                    (void)ax_copy_bounds(child, &btn->bounds);
                    if (default_btn && CFEqual(child, default_btn)) {
                        btn->is_default = true;
                    }
                    if (cancel_btn && CFEqual(child, cancel_btn)) {
                        btn->is_cancel = true;
                    }
                    if (!btn->is_cancel &&
                        (gui_equals_ci(btn->label, "Cancel") ||
                         gui_equals_ci(btn->label, "Don't Save") ||
                         gui_equals_ci(btn->label, "Dismiss") ||
                         gui_equals_ci(btn->label, "Deny") ||
                         gui_equals_ci(btn->label, "Not Now"))) {
                        btn->is_cancel = true;
                    }
                    modal->button_count++;
                }
            }
        } else if (gui_equals_ci(role, "AXStaticText")) {
            /* Safe static prompt text only; never read values on secure apps. */
            if (!is_secure_app) {
                char txt[192];
                txt[0] = '\0';
                if (!ax_copy_string_attr(child, kAXValueAttribute, txt, sizeof(txt))) {
                    gui_copy_cstr(txt, sizeof(txt), title);
                }
                if (txt[0] != '\0') {
                    size_t cur_len = std::strlen(modal->message);
                    if (cur_len == 0u) {
                        gui_copy_cstr(modal->message, sizeof(modal->message), txt);
                    } else if (cur_len + 3u < sizeof(modal->message)) {
                        std::snprintf(modal->message + cur_len,
                                      sizeof(modal->message) - cur_len,
                                      " %s",
                                      txt);
                    }
                }
            }
        } else if (gui_equals_ci(role, "AXGroup") ||
                   gui_equals_ci(role, "AXSplitGroup") ||
                   gui_equals_ci(role, "AXScrollArea") ||
                   gui_equals_ci(role, "AXSheet")) {
            gui_collect_modal_details_ax(child,
                                         is_secure_app,
                                         default_btn,
                                         cancel_btn,
                                         modal,
                                         depth + 1u,
                                         deadline_us);
        }
    }

    CFRelease(children_ref);
}

static void gui_extract_modal_from_ax_win(AXUIElementRef modal_el,
                                          const char *kind,
                                          pid_t pid,
                                          uint32_t parent_window_id,
                                          const char *app_name,
                                          bool is_secure_app,
                                          uint64_t deadline_us,
                                          FcGuiModalList *out_modals) {
    if (!modal_el || !out_modals || out_modals->count >= FC_GUI_MAX_MODALS) {
        return;
    }
    FcGuiModalInfo m;
    std::memset(&m, 0, sizeof(m));
    m.pid = (int32_t)pid;
    m.parent_window_id = parent_window_id;
    gui_copy_cstr(m.kind, sizeof(m.kind), kind ? kind : "dialog");
    gui_copy_cstr(m.app_name, sizeof(m.app_name), app_name ? app_name : "");

    (void)ax_copy_string_attr(modal_el, kAXTitleAttribute, m.title, sizeof(m.title));
    if (m.title[0] == '\0') {
        (void)ax_copy_string_attr(modal_el, kAXDescriptionAttribute, m.title, sizeof(m.title));
    }
    (void)ax_copy_bounds(modal_el, &m.bounds);

    m.window_id = gui_match_cg_window_id(pid, &m.bounds, m.title, false, 0.0, 0.0, false);
    if (m.window_id != 0u && m.window_id == parent_window_id && gui_equals_ci(m.kind, "sheet")) {
        m.window_id = 0u;
    }

    CFTypeRef def_ref = NULL;
    CFTypeRef can_ref = NULL;
    AXUIElementRef def_btn = NULL;
    AXUIElementRef can_btn = NULL;
    if (AXUIElementCopyAttributeValue(modal_el, kAXDefaultButtonAttribute, &def_ref) == kAXErrorSuccess &&
        def_ref && CFGetTypeID(def_ref) == AXUIElementGetTypeID()) {
        def_btn = (AXUIElementRef)def_ref;
    }
    if (AXUIElementCopyAttributeValue(modal_el, kAXCancelButtonAttribute, &can_ref) == kAXErrorSuccess &&
        can_ref && CFGetTypeID(can_ref) == AXUIElementGetTypeID()) {
        can_btn = (AXUIElementRef)can_ref;
    }

    gui_collect_modal_details_ax(modal_el,
                                 is_secure_app,
                                 def_btn,
                                 can_btn,
                                 &m,
                                 0u,
                                 deadline_us);

    if (def_ref) CFRelease(def_ref);
    if (can_ref) CFRelease(can_ref);

    gui_append_modal_unique(out_modals, m);
}

FcGuiStatus fc_gui_platform_detect_modals(uint32_t target_window_id, FcGuiModalList *out_modals) {
    if (!out_modals) {
        return FC_GUI_ERR_INVALID;
    }
    std::memset(out_modals, 0, sizeof(*out_modals));

    uint64_t deadline_us = md_now_us() + 200000u; /* 200 ms hard cap */
    pid_t self_pid = getpid();

    /* Step 1: Detect frontmost system security / notification prompts via CGWindowList. */
    @autoreleasepool {
        CFArrayRef raw = CGWindowListCopyWindowInfo(
            kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
            kCGNullWindowID);
        if (raw) {
            NSArray *list = CFBridgingRelease(raw);
            for (NSDictionary *info in list) {
                if (out_modals->count >= FC_GUI_MAX_MODALS) {
                    break;
                }
                NSString *owner = info[(id)kCGWindowOwnerName];
                if (!owner || owner.length == 0u) continue;
                const char *owner_c = owner.UTF8String;
                if (!owner_c) continue;

                NSNumber *pnum = info[(id)kCGWindowOwnerPID];
                pid_t pid = pnum ? (pid_t)pnum.intValue : 0;
                char bundle[128];
                gui_lookup_app_meta(pid, NULL, 0u, bundle, sizeof(bundle));
                if (!gui_is_system_modal_owner(owner_c, bundle)) {
                    continue;
                }

                NSNumber *alpha_num = info[(id)kCGWindowAlpha];
                if (alpha_num && alpha_num.doubleValue <= 0.01) continue;

                CGRect cb = CGRectZero;
                CFDictionaryRef bdict = (__bridge CFDictionaryRef)info[(id)kCGWindowBounds];
                if (!bdict || !CGRectMakeWithDictionaryRepresentation(bdict, &cb)) continue;
                if (cb.size.width < 60.0 || cb.size.height < 40.0) continue;

                NSNumber *wnum = info[(id)kCGWindowNumber];
                FcGuiModalInfo m;
                std::memset(&m, 0, sizeof(m));
                m.window_id = wnum ? wnum.unsignedIntValue : 0u;
                m.parent_window_id = target_window_id;
                m.pid = (int32_t)pid;
                gui_copy_cstr(m.kind, sizeof(m.kind), "system_prompt");
                gui_copy_cstr(m.app_name, sizeof(m.app_name), owner_c);
                NSString *wtitle = info[(id)kCGWindowName];
                gui_copy_nsstring(m.title, sizeof(m.title), wtitle ? wtitle : owner);
                m.bounds.x = (double)cb.origin.x;
                m.bounds.y = (double)cb.origin.y;
                m.bounds.w = (double)cb.size.width;
                m.bounds.h = (double)cb.size.height;

                gui_append_modal_unique(out_modals, m);
            }
        }
    }

    if (!AXIsProcessTrusted()) {
        return FC_GUI_OK;
    }

    /* Step 2: Inspect target window or frontmost app for AXSheets, kAXModalAttribute, AXDialog. */
    pid_t target_pid = 0;
    GuiCgWindowRecord target_rec;
    bool have_target_rec = false;
    if (target_window_id != 0u) {
        have_target_rec = gui_lookup_cg_window(target_window_id, &target_rec);
        if (have_target_rec) {
            target_pid = (pid_t)target_rec.pid;
        }
    }
    if (target_pid <= 0) {
        @autoreleasepool {
            NSRunningApplication *front = [[NSWorkspace sharedWorkspace] frontmostApplication];
            if (front != nil) {
                target_pid = front.processIdentifier;
            }
        }
    }
    if (target_pid <= 0 || target_pid == self_pid) {
        return FC_GUI_OK;
    }

    char app_name[64];
    char bundle_id[128];
    gui_lookup_app_meta(target_pid, app_name, sizeof(app_name), bundle_id, sizeof(bundle_id));
    if (app_name[0] == '\0' && have_target_rec) {
        gui_copy_cstr(app_name, sizeof(app_name), target_rec.app_name);
    }
    bool is_secure = gui_is_secure_app(app_name, bundle_id);

    AXUIElementRef app_el = AXUIElementCreateApplication(target_pid);
    if (!app_el) {
        return FC_GUI_OK;
    }
    AXUIElementSetMessagingTimeout(app_el, 0.25f);

    std::vector<AXUIElementRef> inspected_wins;
    CFTypeRef focused_ref = NULL;
    if (AXUIElementCopyAttributeValue(app_el, kAXFocusedWindowAttribute, &focused_ref) == kAXErrorSuccess &&
        focused_ref && CFGetTypeID(focused_ref) == AXUIElementGetTypeID()) {
        inspected_wins.push_back((AXUIElementRef)focused_ref);
    } else if (focused_ref) {
        CFRelease(focused_ref);
    }

    CFTypeRef main_ref = NULL;
    if (AXUIElementCopyAttributeValue(app_el, kAXMainWindowAttribute, &main_ref) == kAXErrorSuccess &&
        main_ref && CFGetTypeID(main_ref) == AXUIElementGetTypeID()) {
        bool dup = false;
        for (AXUIElementRef w : inspected_wins) {
            if (CFEqual(w, main_ref)) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            inspected_wins.push_back((AXUIElementRef)main_ref);
        } else {
            CFRelease(main_ref);
        }
    } else if (main_ref) {
        CFRelease(main_ref);
    }

    for (AXUIElementRef win : inspected_wins) {
        if (md_now_us() >= deadline_us || out_modals->count >= FC_GUI_MAX_MODALS) {
            break;
        }
        AXUIElementSetMessagingTimeout(win, 0.25f);

        /* Check kAXSheetsAttribute on this window. */
        CFTypeRef sheets_ref = NULL;
        if (AXUIElementCopyAttributeValue(win, CFSTR("AXSheets"), &sheets_ref) == kAXErrorSuccess &&
            sheets_ref) {
            if (CFGetTypeID(sheets_ref) == CFArrayGetTypeID()) {
                CFArrayRef sheets = (CFArrayRef)sheets_ref;
                CFIndex sc = CFArrayGetCount(sheets);
                uint32_t sheet_parent_wid = target_window_id;
                if (sc > 0 && sheet_parent_wid == 0u) {
                    FcGuiRect pbounds;
                    bool has_pb = ax_copy_bounds(win, &pbounds);
                    char ptitle[192];
                    ptitle[0] = '\0';
                    (void)ax_copy_string_attr(win, kAXTitleAttribute, ptitle, sizeof(ptitle));
                    sheet_parent_wid = gui_match_cg_window_id(target_pid,
                                                              has_pb ? &pbounds : NULL,
                                                              ptitle,
                                                              false,
                                                              0.0,
                                                              0.0,
                                                              true);
                }
                for (CFIndex i = 0; i < sc && out_modals->count < FC_GUI_MAX_MODALS; ++i) {
                    AXUIElementRef sh = (AXUIElementRef)CFArrayGetValueAtIndex(sheets, i);
                    if (sh && CFGetTypeID(sh) == AXUIElementGetTypeID()) {
                        gui_extract_modal_from_ax_win(sh,
                                                      "sheet",
                                                      target_pid,
                                                      sheet_parent_wid,
                                                      app_name,
                                                      is_secure,
                                                      deadline_us,
                                                      out_modals);
                    }
                }
            }
            CFRelease(sheets_ref);
        }

        /* Check if the window itself is modal / AXDialog / AXSystemDialog / AXSheet. */
        bool is_modal_flag = false;
        (void)ax_copy_bool_attr(win, kAXModalAttribute, &is_modal_flag);
        char wrole[48];
        char wsubrole[48];
        (void)ax_copy_string_attr(win, kAXRoleAttribute, wrole, sizeof(wrole));
        (void)ax_copy_string_attr(win, kAXSubroleAttribute, wsubrole, sizeof(wsubrole));

        bool is_dialog = gui_equals_ci(wsubrole, "AXDialog") ||
                         gui_equals_ci(wsubrole, "AXSystemDialog") ||
                         gui_equals_ci(wrole, "AXDialog");
        bool is_sheet = gui_equals_ci(wrole, "AXSheet") || gui_equals_ci(wsubrole, "AXSheet");
        if (is_modal_flag || is_dialog || is_sheet) {
            const char *kind = "dialog";
            if (is_sheet) {
                kind = "sheet";
            } else if (gui_equals_ci(wsubrole, "AXSystemDialog")) {
                kind = "alert";
            }
            gui_extract_modal_from_ax_win(win,
                                          kind,
                                          target_pid,
                                          target_window_id,
                                          app_name,
                                          is_secure,
                                          deadline_us,
                                          out_modals);
        }
    }

    for (AXUIElementRef w : inspected_wins) {
        CFRelease(w);
    }
    CFRelease(app_el);
    return FC_GUI_OK;
}

/* =========================================================================
 * Window Enumeration
 * ========================================================================= */

FcGuiStatus fc_gui_platform_list_windows(FcGuiWindowList *out_list) {
    if (!out_list) {
        return FC_GUI_ERR_INVALID;
    }
    std::memset(out_list, 0, sizeof(*out_list));

    FcGuiDisplayList displays;
    (void)fc_gui_platform_list_displays(&displays);

    @autoreleasepool {
        pid_t front_pid = 0;
        NSRunningApplication *front_app = [[NSWorkspace sharedWorkspace] frontmostApplication];
        if (front_app != nil) {
            front_pid = front_app.processIdentifier;
        }
        out_list->active_pid = (int32_t)front_pid;

        /* Optional quick focused AX window bounds lookup to disambiguate multi-window front app. */
        bool have_front_ax_bounds = false;
        FcGuiRect front_ax_bounds;
        std::memset(&front_ax_bounds, 0, sizeof(front_ax_bounds));
        if (front_pid > 0 && front_pid != getpid() && AXIsProcessTrusted()) {
            AXUIElementRef app_el = AXUIElementCreateApplication(front_pid);
            if (app_el) {
                AXUIElementSetMessagingTimeout(app_el, 0.15f);
                CFTypeRef fw = NULL;
                if (AXUIElementCopyAttributeValue(app_el, kAXFocusedWindowAttribute, &fw) == kAXErrorSuccess &&
                    fw && CFGetTypeID(fw) == AXUIElementGetTypeID()) {
                    have_front_ax_bounds = ax_copy_bounds((AXUIElementRef)fw, &front_ax_bounds);
                }
                if (fw) CFRelease(fw);
                CFRelease(app_el);
            }
        }

        CFArrayRef raw = CGWindowListCopyWindowInfo(
            kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
            kCGNullWindowID);
        if (!raw) {
            return FC_GUI_OK;
        }

        NSArray *windows = CFBridgingRelease(raw);
        std::unordered_map<pid_t, std::string> bundle_cache;
        bool marked_focused = false;
        int32_t fallback_front_idx = -1;

        for (NSDictionary *info in windows) {
            if (out_list->count >= FC_GUI_MAX_WINDOWS) {
                break;
            }
            NSNumber *layer_num = info[(id)kCGWindowLayer];
            int layer = layer_num ? layer_num.intValue : -1;
            bool is_modal_layer = (layer == kCGModalPanelWindowLevel);
            if (layer != 0 && !is_modal_layer) {
                continue;
            }
            NSNumber *alpha_num = info[(id)kCGWindowAlpha];
            if (alpha_num && alpha_num.doubleValue <= 0.01) {
                continue;
            }

            CGRect bounds = CGRectZero;
            CFDictionaryRef bdict = (__bridge CFDictionaryRef)info[(id)kCGWindowBounds];
            if (!bdict || !CGRectMakeWithDictionaryRepresentation(bdict, &bounds)) {
                continue;
            }
            if (bounds.size.width < 40.0 || bounds.size.height < 30.0) {
                continue;
            }

            NSString *owner = info[(id)kCGWindowOwnerName];
            if (!owner || owner.length == 0u) continue;
            const char *owner_c = owner.UTF8String;
            if (!owner_c || gui_is_excluded_system_owner(owner_c)) continue;

            NSNumber *wid_num = info[(id)kCGWindowNumber];
            NSNumber *pid_num = info[(id)kCGWindowOwnerPID];
            if (!wid_num || !pid_num) continue;

            pid_t pid = (pid_t)pid_num.intValue;
            if (pid == getpid()) {
                continue;
            }

            std::string bundle_str;
            auto bit = bundle_cache.find(pid);
            if (bit != bundle_cache.end()) {
                bundle_str = bit->second;
            } else {
                char bbuf[128];
                gui_lookup_app_meta(pid, NULL, 0u, bbuf, sizeof(bbuf));
                bundle_str = bbuf;
                bundle_cache[pid] = bundle_str;
            }

            FcGuiWindowInfo *item = &out_list->items[out_list->count];
            std::memset(item, 0, sizeof(*item));
            item->window_id = wid_num.unsignedIntValue;
            item->pid = (int32_t)pid;
            item->display_id = gui_display_for_rect(&displays, bounds);
            item->bounds.x = (double)bounds.origin.x;
            item->bounds.y = (double)bounds.origin.y;
            item->bounds.w = (double)bounds.size.width;
            item->bounds.h = (double)bounds.size.height;
            item->is_onscreen = true;
            item->is_minimized = false;
            item->is_coding_app = gui_is_coding_app(owner_c, bundle_str.c_str());
            item->is_modal = is_modal_layer || gui_is_system_modal_owner(owner_c, bundle_str.c_str());
            gui_copy_cstr(item->app_name, sizeof(item->app_name), owner_c);
            gui_copy_cstr(item->bundle_or_exe, sizeof(item->bundle_or_exe),
                          bundle_str.empty() ? owner_c : bundle_str.c_str());

            NSString *title = info[(id)kCGWindowName];
            if (title && title.length > 0u) {
                gui_copy_nsstring(item->title, sizeof(item->title), title);
            } else {
                gui_copy_cstr(item->title, sizeof(item->title), owner_c);
            }

            if (front_pid > 0 && pid == front_pid) {
                if (fallback_front_idx < 0) {
                    fallback_front_idx = (int32_t)out_list->count;
                }
                if (!marked_focused && have_front_ax_bounds &&
                    std::fabs(item->bounds.x - front_ax_bounds.x) <= 6.0 &&
                    std::fabs(item->bounds.y - front_ax_bounds.y) <= 6.0 &&
                    std::fabs(item->bounds.w - front_ax_bounds.w) <= 6.0 &&
                    std::fabs(item->bounds.h - front_ax_bounds.h) <= 6.0) {
                    item->is_focused = true;
                    out_list->active_window_id = item->window_id;
                    marked_focused = true;
                }
            }

            out_list->count++;
        }

        if (!marked_focused && fallback_front_idx >= 0 &&
            (uint32_t)fallback_front_idx < out_list->count) {
            out_list->items[fallback_front_idx].is_focused = true;
            out_list->active_window_id = out_list->items[fallback_front_idx].window_id;
        }
    }

    /* Cross-tag any window currently identified as a modal sheet/dialog. */
    FcGuiModalList modals;
    if (fc_gui_platform_detect_modals(out_list->active_window_id, &modals) == FC_GUI_OK &&
        modals.count > 0u) {
        for (uint32_t m = 0u; m < modals.count; ++m) {
            if (modals.items[m].window_id == 0u) continue;
            for (uint32_t w = 0u; w < out_list->count; ++w) {
                if (out_list->items[w].window_id == modals.items[m].window_id) {
                    out_list->items[w].is_modal = true;
                    break;
                }
            }
        }
    }

    return FC_GUI_OK;
}

/* =========================================================================
 * One-Shot Native ScreenCaptureKit Screenshot And ImageIO Encoder
 * ========================================================================= */

static FcGuiStatus gui_capture_sc_image(SCContentFilter *filter,
                                        uint32_t cap_w,
                                        uint32_t cap_h,
                                        bool include_os_cursor,
                                        bool single_window,
                                        CGImageRef *out_img) {
    if (!filter || !out_img || cap_w == 0u || cap_h == 0u) {
        return FC_GUI_ERR_INVALID;
    }
    *out_img = NULL;

    if (@available(macOS 14.0, *)) {
        SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
        cfg.width = (size_t)cap_w;
        cfg.height = (size_t)cap_h;
        cfg.pixelFormat = kCVPixelFormatType_32BGRA;
        cfg.colorSpaceName = kCGColorSpaceSRGB;
        cfg.showsCursor = include_os_cursor ? YES : NO;
        cfg.scalesToFit = YES;
        cfg.captureResolution = SCCaptureResolutionBest;
        if (single_window) {
            cfg.ignoreShadowsSingleWindow = YES;
        }

        FcGuiScImageBox *box = [[FcGuiScImageBox alloc] init];
        [SCScreenshotManager captureImageWithFilter:filter
                                      configuration:cfg
                                  completionHandler:^(CGImageRef sampleImage, NSError *err) {
            @autoreleasepool {
                [box completeWithImage:sampleImage error:err];
            }
        }];

        CGImageRef img = NULL;
        NSError *cap_err = nil;
        if (![box waitSeconds:3 outImage:&img outError:&cap_err]) {
            return FC_GUI_ERR_TIMEOUT;
        }
        if (cap_err != nil || img == NULL) {
            if (img) CGImageRelease(img);
            if (cap_err != nil && cap_err.code == SCStreamErrorUserDeclined) {
                return FC_GUI_ERR_PERM_SCREEN;
            }
            return FC_GUI_ERR_IO;
        }
        *out_img = img;
        return FC_GUI_OK;
    }

    return FC_GUI_ERR_UNSUPPORTED;
}

static FcGuiStatus gui_cgimage_to_bgra(CGImageRef img,
                                       uint8_t **out_bgra,
                                       uint32_t *out_w,
                                       uint32_t *out_h,
                                       uint32_t *out_stride) {
    if (!img || !out_bgra || !out_w || !out_h || !out_stride) {
        return FC_GUI_ERR_INVALID;
    }
    size_t w = CGImageGetWidth(img);
    size_t h = CGImageGetHeight(img);
    if (w == 0u || h == 0u || w > 16384u || h > 16384u) {
        return FC_GUI_ERR_IO;
    }
    size_t stride = w * 4u;
    uint8_t *buf = (uint8_t *)std::calloc(h, stride);
    if (!buf) {
        return FC_GUI_ERR_NOMEM;
    }

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) {
        cs = CGColorSpaceCreateDeviceRGB();
    }
    if (!cs) {
        std::free(buf);
        return FC_GUI_ERR_IO;
    }

    CGBitmapInfo bi = (CGBitmapInfo)kCGBitmapByteOrder32Little |
                      (CGBitmapInfo)kCGImageAlphaPremultipliedFirst;
    CGContextRef ctx = CGBitmapContextCreate(buf, w, h, 8u, stride, cs, bi);
    CGColorSpaceRelease(cs);
    if (!ctx) {
        std::free(buf);
        return FC_GUI_ERR_IO;
    }

    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextSetBlendMode(ctx, kCGBlendModeCopy);
    CGContextDrawImage(ctx, CGRectMake(0.0, 0.0, (CGFloat)w, (CGFloat)h), img);
    CGContextRelease(ctx);

    *out_bgra = buf;
    *out_w = (uint32_t)w;
    *out_h = (uint32_t)h;
    *out_stride = (uint32_t)stride;
    return FC_GUI_OK;
}

FcGuiStatus fc_gui_platform_capture_frame(const FcGuiCaptureOpts *opts, FcGuiRawFrame *out_frame) {
    if (!opts || !out_frame) {
        return FC_GUI_ERR_INVALID;
    }
    std::memset(out_frame, 0, sizeof(*out_frame));

    if (!CGPreflightScreenCaptureAccess()) {
        return FC_GUI_ERR_PERM_SCREEN;
    }

    if (opts->wake_display) {
        bool was_asleep = CGDisplayIsAsleep(CGMainDisplayID()) ? true : false;
        md_macos_wake_display();
        if (was_asleep) {
            gui_sleep_ms(120u);
        }
    }

    FcGuiDisplayList displays;
    (void)fc_gui_platform_list_displays(&displays);

    @autoreleasepool {
        BOOL on_screen_only = (opts->target == FC_CAP_WINDOW) ? NO : YES;
        FcGuiScContentBox *cbox = [[FcGuiScContentBox alloc] init];
        [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                   onScreenWindowsOnly:on_screen_only
                                                     completionHandler:^(SCShareableContent *sc, NSError *err) {
            @autoreleasepool {
                [cbox completeWithContent:sc error:err];
            }
        }];

        SCShareableContent *content = nil;
        NSError *sc_err = nil;
        if (![cbox waitSeconds:3 outContent:&content outError:&sc_err]) {
            return FC_GUI_ERR_TIMEOUT;
        }
        if (sc_err != nil || content == nil) {
            if ((sc_err != nil && sc_err.code == SCStreamErrorUserDeclined) ||
                !CGPreflightScreenCaptureAccess()) {
                return FC_GUI_ERR_PERM_SCREEN;
            }
            return FC_GUI_ERR_IO;
        }

        if (opts->target == FC_CAP_WINDOW) {
            if (opts->window_id == 0u) {
                return FC_GUI_ERR_INVALID;
            }
            SCWindow *matched = nil;
            for (SCWindow *w in content.windows) {
                if ((uint32_t)w.windowID == opts->window_id) {
                    matched = w;
                    break;
                }
            }
            if (matched == nil) {
                return FC_GUI_ERR_NOT_FOUND;
            }

            CGRect wframe = matched.frame;
            if (wframe.size.width < 1.0 || wframe.size.height < 1.0) {
                return FC_GUI_ERR_NOT_ACTIONABLE;
            }

            SCContentFilter *filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:matched];
            double scale = gui_scale_for_rect(&displays, wframe);
            if (@available(macOS 14.0, *)) {
                float pps = filter.pointPixelScale;
                if (pps >= 0.5f && pps <= 4.0f) {
                    scale = (double)pps;
                }
            }

            uint32_t cap_w = (uint32_t)std::max<long long>(1LL, std::llround((double)wframe.size.width * scale));
            uint32_t cap_h = (uint32_t)std::max<long long>(1LL, std::llround((double)wframe.size.height * scale));
            CGImageRef img = NULL;
            FcGuiStatus st = gui_capture_sc_image(filter,
                                                  cap_w,
                                                  cap_h,
                                                  opts->include_os_cursor,
                                                  true,
                                                  &img);
            if (st != FC_GUI_OK) {
                return st;
            }

            st = gui_cgimage_to_bgra(img,
                                     &out_frame->bgra,
                                     &out_frame->width,
                                     &out_frame->height,
                                     &out_frame->stride);
            CGImageRelease(img);
            if (st != FC_GUI_OK) {
                return st;
            }

            gui_copy_cstr(out_frame->transform.coord_space_name,
                          sizeof(out_frame->transform.coord_space_name),
                          "macos_points");
            out_frame->transform.origin_x = (double)wframe.origin.x;
            out_frame->transform.origin_y = (double)wframe.origin.y;
            out_frame->transform.source_w = (double)wframe.size.width;
            out_frame->transform.source_h = (double)wframe.size.height;
            out_frame->transform.backing_w = out_frame->width;
            out_frame->transform.backing_h = out_frame->height;
            out_frame->transform.image_w = out_frame->width;
            out_frame->transform.image_h = out_frame->height;
            out_frame->transform.dpi_scale = (wframe.size.width > 0.0)
                                                 ? ((double)out_frame->width / (double)wframe.size.width)
                                                 : scale;
            out_frame->transform.display_id = 0u;
            out_frame->transform.window_id = opts->window_id;
            out_frame->transform.cropped = true;
            return FC_GUI_OK;
        }

        if (opts->target == FC_CAP_ALL_DISPLAYS && content.displays.count > 1u) {
            /* Stitch every active display into one contiguous top-down BGRA virtual desktop buffer. */
            bool have_union = false;
            double ux0 = 0.0, uy0 = 0.0, ux1 = 0.0, uy1 = 0.0;
            double max_scale = 1.0;

            for (SCDisplay *d in content.displays) {
                CGRect db = CGDisplayBounds(d.displayID);
                if (db.size.width < 1.0 || db.size.height < 1.0) continue;
                double dscale = gui_scale_for_rect(&displays, db);
                max_scale = std::max(max_scale, dscale);
                double x0 = (double)db.origin.x;
                double y0 = (double)db.origin.y;
                double x1 = x0 + (double)db.size.width;
                double y1 = y0 + (double)db.size.height;
                if (!have_union) {
                    ux0 = x0; uy0 = y0; ux1 = x1; uy1 = y1;
                    have_union = true;
                } else {
                    ux0 = std::min(ux0, x0);
                    uy0 = std::min(uy0, y0);
                    ux1 = std::max(ux1, x1);
                    uy1 = std::max(uy1, y1);
                }
            }
            if (!have_union) {
                return FC_GUI_ERR_NOT_FOUND;
            }

            double vw = std::max(1.0, ux1 - ux0);
            double vh = std::max(1.0, uy1 - uy0);
            double comp_scale = max_scale;
            const double kMaxCanvasDim = 8192.0;
            if (vw * comp_scale > kMaxCanvasDim || vh * comp_scale > kMaxCanvasDim) {
                double sx = (double)FC_GUI_MAX_IMAGE_DIM / vw;
                double sy = (double)FC_GUI_MAX_IMAGE_DIM / vh;
                comp_scale = std::max(0.25, std::min(sx, sy));
            }

            uint32_t canvas_w = (uint32_t)std::max<long long>(1LL, std::llround(vw * comp_scale));
            uint32_t canvas_h = (uint32_t)std::max<long long>(1LL, std::llround(vh * comp_scale));
            size_t stride = (size_t)canvas_w * 4u;
            uint8_t *buf = (uint8_t *)std::calloc((size_t)canvas_h, stride);
            if (!buf) {
                return FC_GUI_ERR_NOMEM;
            }
            /* Initialize dead areas between displays as opaque black (BGRA = 0,0,0,255). */
            for (size_t px = 0u; px < (size_t)canvas_w * (size_t)canvas_h; ++px) {
                buf[px * 4u + 3u] = 0xFFu;
            }

            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            if (!cs) cs = CGColorSpaceCreateDeviceRGB();
            if (!cs) {
                std::free(buf);
                return FC_GUI_ERR_IO;
            }

            CGBitmapInfo bi = (CGBitmapInfo)kCGBitmapByteOrder32Little |
                              (CGBitmapInfo)kCGImageAlphaPremultipliedFirst;
            CGContextRef ctx = CGBitmapContextCreate(buf, canvas_w, canvas_h, 8u, stride, cs, bi);
            CGColorSpaceRelease(cs);
            if (!ctx) {
                std::free(buf);
                return FC_GUI_ERR_IO;
            }
            CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
            CGContextSetBlendMode(ctx, kCGBlendModeCopy);

            uint32_t drawn_count = 0u;
            for (SCDisplay *d in content.displays) {
                CGRect db = CGDisplayBounds(d.displayID);
                if (db.size.width < 1.0 || db.size.height < 1.0) continue;

                uint32_t dw = (uint32_t)std::max<long long>(1LL, std::llround((double)db.size.width * comp_scale));
                uint32_t dh = (uint32_t)std::max<long long>(1LL, std::llround((double)db.size.height * comp_scale));
                SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:d excludingWindows:@[]];
                CGImageRef dimg = NULL;
                FcGuiStatus dst = gui_capture_sc_image(filter,
                                                       dw,
                                                       dh,
                                                       opts->include_os_cursor,
                                                       false,
                                                       &dimg);
                if (dst == FC_GUI_OK && dimg != NULL) {
                    double px_x = ((double)db.origin.x - ux0) * comp_scale;
                    double px_y_top = ((double)db.origin.y - uy0) * comp_scale;
                    double px_w = (double)db.size.width * comp_scale;
                    double px_h = (double)db.size.height * comp_scale;
                    /* CGContext default CTM is bottom-up while memory row 0 is visual top. */
                    CGRect dst_rect = CGRectMake(px_x,
                                                 (double)canvas_h - (px_y_top + px_h),
                                                 px_w,
                                                 px_h);
                    CGContextDrawImage(ctx, dst_rect, dimg);
                    CGImageRelease(dimg);
                    drawn_count++;
                }
            }
            CGContextRelease(ctx);

            if (drawn_count == 0u) {
                std::free(buf);
                return FC_GUI_ERR_IO;
            }

            out_frame->bgra = buf;
            out_frame->width = canvas_w;
            out_frame->height = canvas_h;
            out_frame->stride = (uint32_t)stride;
            gui_copy_cstr(out_frame->transform.coord_space_name,
                          sizeof(out_frame->transform.coord_space_name),
                          "macos_points");
            out_frame->transform.origin_x = ux0;
            out_frame->transform.origin_y = uy0;
            out_frame->transform.source_w = vw;
            out_frame->transform.source_h = vh;
            out_frame->transform.backing_w = canvas_w;
            out_frame->transform.backing_h = canvas_h;
            out_frame->transform.image_w = canvas_w;
            out_frame->transform.image_h = canvas_h;
            out_frame->transform.dpi_scale = (double)canvas_w / vw;
            out_frame->transform.display_id = 0u;
            out_frame->transform.window_id = 0u;
            out_frame->transform.cropped = false;
            return FC_GUI_OK;
        }

        /* Single display capture (FC_CAP_PRIMARY_DISPLAY, FC_CAP_DISPLAY_ID, or 1-display ALL). */
        CGDirectDisplayID wanted_did = CGMainDisplayID();
        if (opts->target == FC_CAP_DISPLAY_ID && opts->display_id != 0u) {
            wanted_did = (CGDirectDisplayID)opts->display_id;
        }

        SCDisplay *target_disp = nil;
        for (SCDisplay *d in content.displays) {
            if (d.displayID == wanted_did) {
                target_disp = d;
                break;
            }
        }
        if (target_disp == nil && opts->target != FC_CAP_DISPLAY_ID && content.displays.count > 0u) {
            target_disp = content.displays.firstObject;
        }
        if (target_disp == nil) {
            return FC_GUI_ERR_NOT_FOUND;
        }

        CGRect dbounds = CGDisplayBounds(target_disp.displayID);
        uint32_t bw = 0u;
        uint32_t bh = 0u;
        double dscale = 1.0;
        gui_display_backing_metrics(target_disp.displayID, dbounds, nil, &bw, &bh, &dscale);
        if (bw == 0u || bh == 0u) {
            bw = (uint32_t)std::max<NSInteger>(1, target_disp.width);
            bh = (uint32_t)std::max<NSInteger>(1, target_disp.height);
        }

        SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:target_disp excludingWindows:@[]];
        CGImageRef img = NULL;
        FcGuiStatus st = gui_capture_sc_image(filter,
                                              bw,
                                              bh,
                                              opts->include_os_cursor,
                                              false,
                                              &img);
        if (st != FC_GUI_OK) {
            return st;
        }

        st = gui_cgimage_to_bgra(img,
                                 &out_frame->bgra,
                                 &out_frame->width,
                                 &out_frame->height,
                                 &out_frame->stride);
        CGImageRelease(img);
        if (st != FC_GUI_OK) {
            return st;
        }

        gui_copy_cstr(out_frame->transform.coord_space_name,
                      sizeof(out_frame->transform.coord_space_name),
                      "macos_points");
        out_frame->transform.origin_x = (double)dbounds.origin.x;
        out_frame->transform.origin_y = (double)dbounds.origin.y;
        out_frame->transform.source_w = (double)dbounds.size.width;
        out_frame->transform.source_h = (double)dbounds.size.height;
        out_frame->transform.backing_w = out_frame->width;
        out_frame->transform.backing_h = out_frame->height;
        out_frame->transform.image_w = out_frame->width;
        out_frame->transform.image_h = out_frame->height;
        out_frame->transform.dpi_scale = (dbounds.size.width > 0.0)
                                             ? ((double)out_frame->width / (double)dbounds.size.width)
                                             : dscale;
        out_frame->transform.display_id = (opts->target == FC_CAP_ALL_DISPLAYS)
                                              ? 0u
                                              : (uint32_t)target_disp.displayID;
        out_frame->transform.window_id = 0u;
        out_frame->transform.cropped = false;
        return FC_GUI_OK;
    }
}

FcGuiStatus fc_gui_platform_encode_image(const uint8_t *bgra,
                                         uint32_t width,
                                         uint32_t height,
                                         uint32_t stride,
                                         FcGuiImageFormat format,
                                         uint8_t jpeg_quality,
                                         FcGuiEncodedImage *out_img) {
    if (!bgra || width == 0u || height == 0u || stride < width * 4u || !out_img) {
        return FC_GUI_ERR_INVALID;
    }
    std::memset(out_img, 0, sizeof(*out_img));

    size_t byte_len = (size_t)stride * (size_t)height;
    CGDataProviderRef provider = CGDataProviderCreateWithData(NULL, bgra, byte_len, NULL);
    if (!provider) {
        return FC_GUI_ERR_NOMEM;
    }

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) {
        cs = CGColorSpaceCreateDeviceRGB();
    }
    if (!cs) {
        CGDataProviderRelease(provider);
        return FC_GUI_ERR_IO;
    }

    /* Desktop screenshots are opaque; SkipFirst avoids JPEG alpha warnings and trims PNG size. */
    CGBitmapInfo bi = (CGBitmapInfo)kCGBitmapByteOrder32Little |
                      (CGBitmapInfo)kCGImageAlphaNoneSkipFirst;
    CGImageRef img = CGImageCreate(width,
                                   height,
                                   8u,
                                   32u,
                                   stride,
                                   cs,
                                   bi,
                                   provider,
                                   NULL,
                                   false,
                                   kCGRenderingIntentDefault);
    CGColorSpaceRelease(cs);
    CGDataProviderRelease(provider);
    if (!img) {
        return FC_GUI_ERR_IO;
    }

    CFMutableDataRef mdata = CFDataCreateMutable(kCFAllocatorDefault, 0);
    if (!mdata) {
        CGImageRelease(img);
        return FC_GUI_ERR_NOMEM;
    }

    CFStringRef uti = (format == FC_IMG_PNG) ? CFSTR("public.png") : CFSTR("public.jpeg");
    CGImageDestinationRef dest = CGImageDestinationCreateWithData(mdata, uti, 1u, NULL);
    if (!dest) {
        CFRelease(mdata);
        CGImageRelease(img);
        return FC_GUI_ERR_IO;
    }

    CFDictionaryRef props = NULL;
    if (format == FC_IMG_JPEG) {
        uint8_t q_u8 = (jpeg_quality == 0u) ? (uint8_t)FC_GUI_DEFAULT_JPEG_QUALITY : jpeg_quality;
        if (q_u8 > 100u) q_u8 = 100u;
        double q_dbl = (double)q_u8 / 100.0;
        CFNumberRef q_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &q_dbl);
        if (q_num) {
            const void *keys[1] = { kCGImageDestinationLossyCompressionQuality };
            const void *vals[1] = { q_num };
            props = CFDictionaryCreate(kCFAllocatorDefault,
                                       keys,
                                       vals,
                                       1,
                                       &kCFTypeDictionaryKeyCallBacks,
                                       &kCFTypeDictionaryValueCallBacks);
            CFRelease(q_num);
        }
    }

    CGImageDestinationAddImage(dest, img, props);
    bool finalized = CGImageDestinationFinalize(dest) ? true : false;
    if (props) CFRelease(props);
    CFRelease(dest);
    CGImageRelease(img);

    if (!finalized) {
        CFRelease(mdata);
        return FC_GUI_ERR_IO;
    }

    CFIndex out_len = CFDataGetLength(mdata);
    if (out_len <= 0) {
        CFRelease(mdata);
        return FC_GUI_ERR_IO;
    }

    uint8_t *copy = (uint8_t *)std::malloc((size_t)out_len);
    if (!copy) {
        CFRelease(mdata);
        return FC_GUI_ERR_NOMEM;
    }
    std::memcpy(copy, CFDataGetBytePtr(mdata), (size_t)out_len);
    CFRelease(mdata);

    out_img->bytes = copy;
    out_img->len = (size_t)out_len;
    out_img->format = format;
    out_img->mime_type = (format == FC_IMG_PNG) ? "image/png" : "image/jpeg";
    return FC_GUI_OK;
}

/* =========================================================================
 * Native Zero-Dependency Apple Vision OCR (VNRecognizeTextRequest)
 * ========================================================================= */

static void gui_trim_ocr_text(const char *src, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0u) return;
    dst[0] = '\0';
    if (!src) return;
    size_t len = std::strlen(src);
    size_t start = 0u;
    while (start < len && (unsigned char)src[start] <= 0x20u) {
        ++start;
    }
    while (len > start && (unsigned char)src[len - 1u] <= 0x20u) {
        --len;
    }
    size_t out_n = 0u;
    for (size_t i = start; i < len && out_n + 1u < dst_cap; ++i) {
        char ch = src[i];
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            ch = ' ';
        }
        dst[out_n++] = ch;
    }
    dst[out_n] = '\0';
}

FcGuiStatus fc_gui_platform_ocr(const FcGuiRawFrame *frame,
                                bool accurate,
                                const char *language_hint,
                                FcGuiOcrResult *out_ocr) {
    if (!frame || !frame->bgra || frame->width == 0u || frame->height == 0u ||
        frame->stride < frame->width * 4u || !out_ocr) {
        return FC_GUI_ERR_INVALID;
    }
    std::memset(out_ocr, 0, sizeof(*out_ocr));
    gui_copy_cstr(out_ocr->engine, sizeof(out_ocr->engine), "apple_vision");

    uint64_t start_us = md_now_us();

    size_t byte_len = (size_t)frame->stride * (size_t)frame->height;
    CGDataProviderRef provider = CGDataProviderCreateWithData(NULL, frame->bgra, byte_len, NULL);
    if (!provider) {
        return FC_GUI_ERR_NOMEM;
    }

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) {
        cs = CGColorSpaceCreateDeviceRGB();
    }
    if (!cs) {
        CGDataProviderRelease(provider);
        return FC_GUI_ERR_IO;
    }

    CGBitmapInfo bi = (CGBitmapInfo)kCGBitmapByteOrder32Little |
                      (CGBitmapInfo)kCGImageAlphaNoneSkipFirst;
    CGImageRef cg_img = CGImageCreate(frame->width,
                                      frame->height,
                                      8u,
                                      32u,
                                      frame->stride,
                                      cs,
                                      bi,
                                      provider,
                                      NULL,
                                      false,
                                      kCGRenderingIntentDefault);
    CGColorSpaceRelease(cs);
    CGDataProviderRelease(provider);
    if (!cg_img) {
        return FC_GUI_ERR_IO;
    }

    bool have_valid_transform = (frame->transform.source_w > 0.0 &&
                                 frame->transform.source_h > 0.0 &&
                                 frame->transform.image_w > 0u &&
                                 frame->transform.image_h > 0u);
    std::vector<FcGuiOcrLine> collected;
    FcGuiStatus ret_st = FC_GUI_OK;

    @autoreleasepool {
        VNRecognizeTextRequest *req = [[VNRecognizeTextRequest alloc] init];
        req.recognitionLevel = accurate
                                   ? VNRequestTextRecognitionLevelAccurate
                                   : VNRequestTextRecognitionLevelFast;
        req.usesLanguageCorrection = accurate ? YES : NO;
        req.minimumTextHeight = 0.0f;

        if (language_hint && language_hint[0] != '\0') {
            NSMutableArray<NSString *> *langs = [NSMutableArray array];
            NSString *raw_hint = [NSString stringWithUTF8String:language_hint];
            if (raw_hint != nil) {
                NSArray<NSString *> *parts = [raw_hint componentsSeparatedByString:@","];
                NSCharacterSet *ws = [NSCharacterSet whitespaceAndNewlineCharacterSet];
                for (NSString *part in parts) {
                    NSString *trimmed = [part stringByTrimmingCharactersInSet:ws];
                    if (trimmed.length > 0u) {
                        [langs addObject:trimmed];
                    }
                }
            }
            if (langs.count > 0u) {
                req.recognitionLanguages = langs;
                if (@available(macOS 13.0, *)) {
                    req.automaticallyDetectsLanguage = NO;
                }
            }
        } else {
            if (@available(macOS 13.0, *)) {
                req.automaticallyDetectsLanguage = accurate ? YES : NO;
            }
        }

        VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:cg_img
                                                                                options:@{}];
        NSError *vn_err = nil;
        BOOL ok = [handler performRequests:@[req] error:&vn_err];
        if (!ok || vn_err != nil) {
            ret_st = FC_GUI_ERR_IO;
        } else {
            NSArray<VNRecognizedTextObservation *> *results = req.results;
            if (results != nil && results.count > 0u) {
                collected.reserve(std::min<size_t>((size_t)results.count, (size_t)FC_GUI_MAX_OCR_LINES));
                for (VNRecognizedTextObservation *obs in results) {
                    VNRecognizedText *cand = [[obs topCandidates:1] firstObject];
                    if (cand == nil || cand.string == nil || cand.string.length == 0u) {
                        continue;
                    }
                    const char *utf8 = cand.string.UTF8String;
                    if (!utf8 || utf8[0] == '\0') {
                        continue;
                    }

                    FcGuiOcrLine line;
                    std::memset(&line, 0, sizeof(line));
                    gui_trim_ocr_text(utf8, line.text, sizeof(line.text));
                    if (line.text[0] == '\0') {
                        continue;
                    }

                    /* Convert Vision bottom-left normalized rect to top-down image pixels, then host coords. */
                    CGRect bb = obs.boundingBox;
                    double img_x0 = (double)bb.origin.x * (double)frame->width;
                    double img_x1 = (double)(bb.origin.x + bb.size.width) * (double)frame->width;
                    double img_y0 = (1.0 - (double)(bb.origin.y + bb.size.height)) * (double)frame->height;
                    double img_y1 = (1.0 - (double)bb.origin.y) * (double)frame->height;

                    double hx0 = img_x0;
                    double hy0 = img_y0;
                    double hx1 = img_x1;
                    double hy1 = img_y1;
                    if (have_valid_transform) {
                        (void)fc_gui_transform_to_host(&frame->transform,
                                                       FC_GUI_SPACE_IMAGE,
                                                       img_x0, img_y0,
                                                       &hx0, &hy0);
                        (void)fc_gui_transform_to_host(&frame->transform,
                                                       FC_GUI_SPACE_IMAGE,
                                                       img_x1, img_y1,
                                                       &hx1, &hy1);
                    }

                    line.bounds.x = std::min(hx0, hx1);
                    line.bounds.y = std::min(hy0, hy1);
                    line.bounds.w = std::max(0.0, std::fabs(hx1 - hx0));
                    line.bounds.h = std::max(0.0, std::fabs(hy1 - hy0));
                    double conf = (double)cand.confidence;
                    line.confidence = std::max(0.0, std::min(1.0, conf));
                    collected.push_back(line);
                }
            }
        }
    }

    CGImageRelease(cg_img);

    if (ret_st != FC_GUI_OK) {
        out_ocr->elapsed_ms = (uint32_t)((md_now_us() - start_us) / 1000u);
        return ret_st;
    }

    /* Sort strictly by (y, x) first (strict weak ordering), then cluster rows and sort each row by x. */
    std::sort(collected.begin(), collected.end(),
              [](const FcGuiOcrLine &a, const FcGuiOcrLine &b) {
                  if (a.bounds.y != b.bounds.y) return a.bounds.y < b.bounds.y;
                  return a.bounds.x < b.bounds.x;
              });
    for (size_t row_start = 0u; row_start < collected.size();) {
        double anchor_y = collected[row_start].bounds.y;
        double anchor_h = collected[row_start].bounds.h;
        double row_tol = std::max(4.0, anchor_h * 0.5);
        size_t row_end = row_start + 1u;
        while (row_end < collected.size() &&
               std::fabs(collected[row_end].bounds.y - anchor_y) <= row_tol) {
            ++row_end;
        }
        if (row_end - row_start > 1u) {
            std::sort(collected.begin() + (ptrdiff_t)row_start,
                      collected.begin() + (ptrdiff_t)row_end,
                      [](const FcGuiOcrLine &a, const FcGuiOcrLine &b) {
                          if (a.bounds.x != b.bounds.x) return a.bounds.x < b.bounds.x;
                          return a.bounds.y < b.bounds.y;
                      });
        }
        row_start = row_end;
    }

    if (collected.size() > (size_t)FC_GUI_MAX_OCR_LINES) {
        collected.resize((size_t)FC_GUI_MAX_OCR_LINES);
    }

    if (!collected.empty()) {
        size_t n = collected.size();
        FcGuiOcrLine *arr = (FcGuiOcrLine *)std::calloc(n, sizeof(FcGuiOcrLine));
        if (!arr) {
            return FC_GUI_ERR_NOMEM;
        }
        for (size_t i = 0u; i < n; ++i) {
            arr[i] = collected[i];
            arr[i].id = (uint32_t)(i + 1u);
        }
        out_ocr->lines = arr;
        out_ocr->count = (uint32_t)n;
        out_ocr->capacity = (uint32_t)n;
    }

    out_ocr->elapsed_ms = (uint32_t)((md_now_us() - start_us) / 1000u);
    return FC_GUI_OK;
}

/* =========================================================================
 * Native AXUIElement Tree, Hit-Test, Validation, And Native Actions
 * ========================================================================= */

static FcGuiRole gui_map_ax_role(const char *raw_role, const char *subrole) {
    if (gui_equals_ci(subrole, "AXSecureTextField") || gui_contains_ci(subrole, "Secure")) {
        return FC_ROLE_PASSWORD;
    }
    if (gui_equals_ci(subrole, "AXSearchField")) return FC_ROLE_SEARCHFIELD;
    if (gui_equals_ci(subrole, "AXSwitch") || gui_equals_ci(subrole, "AXToggle")) {
        return FC_ROLE_SWITCH;
    }
    if (gui_equals_ci(subrole, "AXDialog") || gui_equals_ci(subrole, "AXSystemDialog")) {
        return FC_ROLE_DIALOG;
    }
    if (gui_equals_ci(subrole, "AXSheet")) return FC_ROLE_SHEET;
    if (gui_equals_ci(subrole, "AXTabButton")) return FC_ROLE_TAB;

    if (gui_equals_ci(raw_role, "AXWindow"))              return FC_ROLE_WINDOW;
    if (gui_equals_ci(raw_role, "AXSheet"))               return FC_ROLE_SHEET;
    if (gui_equals_ci(raw_role, "AXDialog"))              return FC_ROLE_DIALOG;
    if (gui_equals_ci(raw_role, "AXAlert"))               return FC_ROLE_ALERT;
    if (gui_equals_ci(raw_role, "AXButton"))              return FC_ROLE_BUTTON;
    if (gui_equals_ci(raw_role, "AXMenuButton"))          return FC_ROLE_BUTTON;
    if (gui_equals_ci(raw_role, "AXDisclosureTriangle"))  return FC_ROLE_BUTTON;
    if (gui_equals_ci(raw_role, "AXIncrementor"))         return FC_ROLE_BUTTON;
    if (gui_equals_ci(raw_role, "AXPopUpButton"))         return FC_ROLE_COMBOBOX;
    if (gui_equals_ci(raw_role, "AXComboBox"))            return FC_ROLE_COMBOBOX;
    if (gui_equals_ci(raw_role, "AXLink"))                return FC_ROLE_LINK;
    if (gui_equals_ci(raw_role, "AXTextField"))           return FC_ROLE_TEXTFIELD;
    if (gui_equals_ci(raw_role, "AXTextArea"))            return FC_ROLE_TEXTAREA;
    if (gui_equals_ci(raw_role, "AXCheckBox"))            return FC_ROLE_CHECKBOX;
    if (gui_equals_ci(raw_role, "AXRadioButton"))         return FC_ROLE_RADIO;
    if (gui_equals_ci(raw_role, "AXList"))                return FC_ROLE_LISTBOX;
    if (gui_equals_ci(raw_role, "AXListItem"))            return FC_ROLE_LISTITEM;
    if (gui_equals_ci(raw_role, "AXTabGroup"))            return FC_ROLE_TABLIST;
    if (gui_equals_ci(raw_role, "AXTable"))               return FC_ROLE_TABLE;
    if (gui_equals_ci(raw_role, "AXGrid"))                return FC_ROLE_TABLE;
    if (gui_equals_ci(raw_role, "AXRow"))                 return FC_ROLE_ROW;
    if (gui_equals_ci(raw_role, "AXOutlineRow"))          return FC_ROLE_TREEITEM;
    if (gui_equals_ci(raw_role, "AXCell"))                return FC_ROLE_CELL;
    if (gui_equals_ci(raw_role, "AXOutline"))             return FC_ROLE_TREE;
    if (gui_equals_ci(raw_role, "AXToolbar"))             return FC_ROLE_TOOLBAR;
    if (gui_equals_ci(raw_role, "AXMenuBar"))             return FC_ROLE_MENUBAR;
    if (gui_equals_ci(raw_role, "AXMenu"))                return FC_ROLE_MENU;
    if (gui_equals_ci(raw_role, "AXMenuItem"))            return FC_ROLE_MENUITEM;
    if (gui_equals_ci(raw_role, "AXMenuBarItem"))         return FC_ROLE_MENUITEM;
    if (gui_equals_ci(raw_role, "AXSlider"))              return FC_ROLE_SLIDER;
    if (gui_equals_ci(raw_role, "AXScrollBar"))           return FC_ROLE_SCROLLBAR;
    if (gui_equals_ci(raw_role, "AXProgressIndicator"))   return FC_ROLE_PROGRESSBAR;
    if (gui_equals_ci(raw_role, "AXBusyIndicator"))       return FC_ROLE_PROGRESSBAR;
    if (gui_equals_ci(raw_role, "AXImage"))               return FC_ROLE_IMAGE;
    if (gui_equals_ci(raw_role, "AXStaticText"))          return FC_ROLE_TEXT;
    if (gui_equals_ci(raw_role, "AXHeading"))             return FC_ROLE_HEADING;
    if (gui_equals_ci(raw_role, "AXWebArea"))             return FC_ROLE_WEBAREA;
    if (gui_equals_ci(raw_role, "AXScrollArea"))          return FC_ROLE_PANE;
    if (gui_equals_ci(raw_role, "AXSplitGroup"))          return FC_ROLE_PANE;
    if (gui_equals_ci(raw_role, "AXPopover"))             return FC_ROLE_PANE;
    if (gui_equals_ci(raw_role, "AXGroup"))               return FC_ROLE_GROUP;
    if (gui_equals_ci(raw_role, "AXRadioGroup"))          return FC_ROLE_GROUP;
    return FC_ROLE_UNKNOWN;
}

static bool gui_role_is_interactive(FcGuiRole role) {
    switch (role) {
        case FC_ROLE_BUTTON:
        case FC_ROLE_LINK:
        case FC_ROLE_TEXTFIELD:
        case FC_ROLE_TEXTAREA:
        case FC_ROLE_SEARCHFIELD:
        case FC_ROLE_PASSWORD:
        case FC_ROLE_CHECKBOX:
        case FC_ROLE_RADIO:
        case FC_ROLE_SWITCH:
        case FC_ROLE_COMBOBOX:
        case FC_ROLE_LISTITEM:
        case FC_ROLE_TAB:
        case FC_ROLE_TREEITEM:
        case FC_ROLE_MENUITEM:
        case FC_ROLE_SLIDER:
            return true;
        default:
            return false;
    }
}

static bool gui_role_takes_value(FcGuiRole role) {
    switch (role) {
        case FC_ROLE_TEXTFIELD:
        case FC_ROLE_TEXTAREA:
        case FC_ROLE_SEARCHFIELD:
        case FC_ROLE_COMBOBOX:
        case FC_ROLE_CHECKBOX:
        case FC_ROLE_RADIO:
        case FC_ROLE_SWITCH:
        case FC_ROLE_SLIDER:
        case FC_ROLE_PROGRESSBAR:
        case FC_ROLE_TEXT:
        case FC_ROLE_HEADING:
        case FC_ROLE_CELL:
        case FC_ROLE_TAB:
            return true;
        default:
            return false;
    }
}

static bool gui_role_is_text_input(FcGuiRole role) {
    return (role == FC_ROLE_TEXTFIELD ||
            role == FC_ROLE_TEXTAREA ||
            role == FC_ROLE_SEARCHFIELD ||
            role == FC_ROLE_PASSWORD ||
            role == FC_ROLE_COMBOBOX);
}

static bool gui_rect_intersects(const FcGuiRect &a, const FcGuiRect &b) {
    if (a.w <= 0.0 || a.h <= 0.0 || b.w <= 0.0 || b.h <= 0.0) {
        return false;
    }
    const double tol = 2.0;
    return (a.x < b.x + b.w + tol &&
            a.x + a.w + tol > b.x &&
            a.y < b.y + b.h + tol &&
            a.y + a.h + tol > b.y);
}

static CFArrayRef gui_ax_batch1_attrs(bool include_children) {
    static CFArrayRef s_with_children = NULL;
    static CFArrayRef s_leaf = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        CFStringRef k_all[17] = {
            kAXRoleAttribute,             /* 0 */
            kAXSubroleAttribute,          /* 1 */
            kAXTitleAttribute,            /* 2 */
            kAXDescriptionAttribute,      /* 3 */
            kAXHelpAttribute,             /* 4 */
            kAXIdentifierAttribute,       /* 5 */
            kAXPositionAttribute,         /* 6 */
            kAXSizeAttribute,             /* 7 */
            kAXEnabledAttribute,          /* 8 */
            kAXFocusedAttribute,          /* 9 */
            kAXSelectedAttribute,         /* 10 */
            kAXExpandedAttribute,         /* 11 */
            kAXDisclosingAttribute,       /* 12 */
            kAXModalAttribute,            /* 13 */
            kAXPlaceholderValueAttribute, /* 14 */
            CFSTR("AXDOMIdentifier"),     /* 15 */
            kAXChildrenAttribute          /* 16 */
        };
        s_with_children = CFArrayCreate(kCFAllocatorDefault,
                                        (const void **)k_all,
                                        17,
                                        &kCFTypeArrayCallBacks);
        s_leaf = CFArrayCreate(kCFAllocatorDefault,
                               (const void **)k_all,
                               16,
                               &kCFTypeArrayCallBacks);
    });
    return include_children ? s_with_children : s_leaf;
}

static void gui_populate_node_actions(AXUIElementRef el, FcGuiAxNode *node) {
    if (!el || !node) {
        return;
    }
    CFArrayRef actions = NULL;
    if (AXUIElementCopyActionNames(el, &actions) == kAXErrorSuccess && actions) {
        CFIndex n = CFArrayGetCount(actions);
        for (CFIndex i = 0; i < n; ++i) {
            CFTypeRef item = CFArrayGetValueAtIndex(actions, i);
            char aname[64];
            if (!ax_val_to_cstr(item, aname, sizeof(aname))) continue;
            if (gui_equals_ci(aname, "AXPress") ||
                gui_equals_ci(aname, "AXConfirm") ||
                gui_equals_ci(aname, "AXOpen")) {
                node->actions |= FC_ACT_PRESS;
            } else if (gui_equals_ci(aname, "AXShowMenu") ||
                       gui_equals_ci(aname, "AXShowAlternateUI")) {
                node->actions |= FC_ACT_SHOW_MENU;
            } else if (gui_equals_ci(aname, "AXPick")) {
                node->actions |= FC_ACT_SELECT;
            } else if (gui_equals_ci(aname, "AXScrollToVisible") ||
                       gui_equals_ci(aname, "AXIncrement") ||
                       gui_equals_ci(aname, "AXDecrement")) {
                node->actions |= FC_ACT_SCROLL;
            }
        }
        CFRelease(actions);
    }

    if ((node->actions & FC_ACT_PRESS) != 0u) {
        if (node->role == FC_ROLE_CHECKBOX || node->role == FC_ROLE_SWITCH) {
            node->actions |= FC_ACT_TOGGLE;
        } else if (node->role == FC_ROLE_RADIO ||
                   node->role == FC_ROLE_TAB ||
                   node->role == FC_ROLE_LISTITEM ||
                   node->role == FC_ROLE_TREEITEM) {
            node->actions |= FC_ACT_SELECT;
        }
    }
    if (gui_equals_ci(node->raw_role, "AXDisclosureTriangle") ||
        node->role == FC_ROLE_TREEITEM) {
        node->actions |= FC_ACT_EXPAND;
    }

    Boolean can_focus = false;
    if (AXUIElementIsAttributeSettable(el, kAXFocusedAttribute, &can_focus) == kAXErrorSuccess &&
        can_focus) {
        node->actions |= FC_ACT_FOCUS;
    }
    if (gui_role_is_text_input(node->role) || node->role == FC_ROLE_SLIDER) {
        /* IsAttributeSettable never reads the value, so it is safe on password fields too. */
        Boolean can_set = false;
        if (AXUIElementIsAttributeSettable(el, kAXValueAttribute, &can_set) == kAXErrorSuccess) {
            if (can_set) {
                node->actions |= FC_ACT_SET_VALUE;
            } else {
                node->states |= FC_STATE_READONLY;
            }
        }
    }
}

/*
 * Extract normalized node metadata with MANDATORY FAIL-CLOSED redaction:
 * kAXSubroleAttribute and owner-app security are checked BEFORE kAXValueAttribute
 * is ever requested. If fetch_children is true, *out_children receives a retained
 * CFArrayRef when available.
 */
static bool gui_extract_ax_node(AXUIElementRef el,
                                bool is_secure_app,
                                const FcGuiRect *window_bounds,
                                bool fetch_children,
                                bool fetch_actions,
                                FcGuiAxNode *out_node,
                                CFArrayRef *out_children) {
    if (!el || !out_node) {
        return false;
    }
    std::memset(out_node, 0, sizeof(*out_node));
    out_node->parent_idx = -1;
    if (out_children) {
        *out_children = NULL;
    }

    CFArrayRef attr_keys = gui_ax_batch1_attrs(fetch_children);
    CFArrayRef vals = NULL;
    AXError err = AXUIElementCopyMultipleAttributeValues(el, attr_keys, 0, &vals);
    if (err != kAXErrorSuccess || !vals) {
        if (vals) CFRelease(vals);
        return false;
    }

    CFIndex count = CFArrayGetCount(vals);
    if (count < 16) {
        CFRelease(vals);
        return false;
    }

    AXError role_err = kAXErrorSuccess;
    CFTypeRef v_role = CFArrayGetValueAtIndex(vals, 0);
    if (ax_val_is_error(v_role, &role_err) && role_err == kAXErrorInvalidUIElement) {
        CFRelease(vals);
        return false;
    }

    (void)ax_val_to_cstr(v_role, out_node->raw_role, sizeof(out_node->raw_role));
    (void)ax_val_to_cstr(CFArrayGetValueAtIndex(vals, 1), out_node->subrole, sizeof(out_node->subrole));

    char title[FC_GUI_NAME_CAP];
    char desc[FC_GUI_NAME_CAP];
    char help[FC_GUI_NAME_CAP];
    char placeholder[FC_GUI_NAME_CAP];
    char ident[FC_GUI_IDENT_CAP];
    char dom_id[FC_GUI_IDENT_CAP];
    (void)ax_val_to_cstr(CFArrayGetValueAtIndex(vals, 2), title, sizeof(title));
    (void)ax_val_to_cstr(CFArrayGetValueAtIndex(vals, 3), desc, sizeof(desc));
    (void)ax_val_to_cstr(CFArrayGetValueAtIndex(vals, 4), help, sizeof(help));
    (void)ax_val_to_cstr(CFArrayGetValueAtIndex(vals, 5), ident, sizeof(ident));
    (void)ax_val_to_cstr(CFArrayGetValueAtIndex(vals, 14), placeholder, sizeof(placeholder));
    (void)ax_val_to_cstr(CFArrayGetValueAtIndex(vals, 15), dom_id, sizeof(dom_id));

    if (title[0] != '\0') {
        gui_copy_cstr(out_node->name, sizeof(out_node->name), title);
    } else if (desc[0] != '\0') {
        gui_copy_cstr(out_node->name, sizeof(out_node->name), desc);
    } else if (placeholder[0] != '\0') {
        gui_copy_cstr(out_node->name, sizeof(out_node->name), placeholder);
    } else if (help[0] != '\0') {
        gui_copy_cstr(out_node->name, sizeof(out_node->name), help);
    }

    if (ident[0] != '\0') {
        gui_copy_cstr(out_node->identifier, sizeof(out_node->identifier), ident);
    } else if (dom_id[0] != '\0') {
        gui_copy_cstr(out_node->identifier, sizeof(out_node->identifier), dom_id);
    }

    CGPoint pt = CGPointZero;
    CGSize sz = CGSizeZero;
    bool has_pos = ax_val_to_point(CFArrayGetValueAtIndex(vals, 6), &pt);
    bool has_sz = ax_val_to_size(CFArrayGetValueAtIndex(vals, 7), &sz);
    if (has_pos && has_sz) {
        out_node->bounds.x = (double)pt.x;
        out_node->bounds.y = (double)pt.y;
        out_node->bounds.w = std::max(0.0, (double)sz.width);
        out_node->bounds.h = std::max(0.0, (double)sz.height);
    }

    bool b_enabled = true;
    if (ax_val_to_bool(CFArrayGetValueAtIndex(vals, 8), &b_enabled)) {
        if (b_enabled) out_node->states |= FC_STATE_ENABLED;
    } else {
        /* Many non-control elements omit AXEnabled; default enabled unless explicitly false. */
        out_node->states |= FC_STATE_ENABLED;
    }

    bool b_val = false;
    if (ax_val_to_bool(CFArrayGetValueAtIndex(vals, 9), &b_val) && b_val) {
        out_node->states |= FC_STATE_FOCUSED;
    }
    if (ax_val_to_bool(CFArrayGetValueAtIndex(vals, 10), &b_val) && b_val) {
        out_node->states |= FC_STATE_SELECTED;
    }
    if ((ax_val_to_bool(CFArrayGetValueAtIndex(vals, 11), &b_val) && b_val) ||
        (ax_val_to_bool(CFArrayGetValueAtIndex(vals, 12), &b_val) && b_val)) {
        out_node->states |= FC_STATE_EXPANDED;
    }
    if (ax_val_to_bool(CFArrayGetValueAtIndex(vals, 13), &b_val) && b_val) {
        out_node->states |= FC_STATE_MODAL;
    }

    if (fetch_children && out_children && count >= 17) {
        CFTypeRef ch = CFArrayGetValueAtIndex(vals, 16);
        if (ch && CFGetTypeID(ch) == CFArrayGetTypeID()) {
            *out_children = (CFArrayRef)CFRetain(ch);
        }
    }

    CFRelease(vals);

    out_node->role = gui_map_ax_role(out_node->raw_role, out_node->subrole);

    /* MANDATORY FAIL-CLOSED PASSWORD / SECRET REDACTION BEFORE READING kAXValueAttribute. */
    bool explicit_secure = gui_equals_ci(out_node->subrole, "AXSecureTextField") ||
                           gui_contains_ci(out_node->subrole, "Secure") ||
                           gui_contains_ci(out_node->raw_role, "Secure");
    bool secure_value_blocked = explicit_secure || is_secure_app;

    if (explicit_secure ||
        (is_secure_app && (gui_role_is_text_input(out_node->role) || out_node->role == FC_ROLE_TEXT))) {
        out_node->role = FC_ROLE_PASSWORD;
        out_node->states |= FC_STATE_PASSWORD;
        gui_copy_cstr(out_node->value, sizeof(out_node->value), "[REDACTED]");
    } else if (!secure_value_blocked &&
               (gui_role_takes_value(out_node->role) ||
                (out_node->role == FC_ROLE_UNKNOWN && out_node->name[0] == '\0'))) {
        CFTypeRef val_ref = NULL;
        if (AXUIElementCopyAttributeValue(el, kAXValueAttribute, &val_ref) == kAXErrorSuccess &&
            val_ref) {
            if (out_node->role == FC_ROLE_CHECKBOX ||
                out_node->role == FC_ROLE_SWITCH ||
                out_node->role == FC_ROLE_RADIO) {
                int iv = 0;
                if (CFGetTypeID(val_ref) == CFNumberGetTypeID() &&
                    CFNumberGetValue((CFNumberRef)val_ref, kCFNumberIntType, &iv)) {
                    if (iv == 1) out_node->states |= FC_STATE_CHECKED;
                    else if (iv == 2) out_node->states |= FC_STATE_MIXED;
                } else if (CFGetTypeID(val_ref) == CFBooleanGetTypeID() &&
                           CFBooleanGetValue((CFBooleanRef)val_ref)) {
                    out_node->states |= FC_STATE_CHECKED;
                }
            }
            (void)ax_val_to_cstr(val_ref, out_node->value, sizeof(out_node->value));
            CFRelease(val_ref);
        }

        if (out_node->name[0] == '\0' &&
            out_node->value[0] != '\0' &&
            (out_node->role == FC_ROLE_TEXT || out_node->role == FC_ROLE_HEADING)) {
            gui_copy_cstr(out_node->name, sizeof(out_node->name), out_node->value);
        }
    }

    /* Check offscreen geometry. */
    if (!has_pos || !has_sz || out_node->bounds.w <= 0.5 || out_node->bounds.h <= 0.5) {
        out_node->states |= FC_STATE_OFFSCREEN;
    } else if (window_bounds && window_bounds->w > 1.0 && window_bounds->h > 1.0) {
        if (!gui_rect_intersects(out_node->bounds, *window_bounds)) {
            out_node->states |= FC_STATE_OFFSCREEN;
        }
    }

    out_node->is_interactive = gui_role_is_interactive(out_node->role);

    if (fetch_actions) {
        gui_populate_node_actions(el, out_node);
        if (!out_node->is_interactive &&
            ((out_node->actions & (FC_ACT_PRESS | FC_ACT_SET_VALUE | FC_ACT_TOGGLE)) != 0u) &&
            out_node->role != FC_ROLE_WINDOW &&
            out_node->role != FC_ROLE_PANE &&
            out_node->role != FC_ROLE_GROUP &&
            out_node->role != FC_ROLE_WEBAREA) {
            out_node->is_interactive = true;
        }
    }

    return true;
}

static bool gui_activate_web_ax_for_pid(pid_t pid, AXUIElementRef app_el, bool *out_newly_activated) {
    if (out_newly_activated) *out_newly_activated = false;
    if (pid <= 0 || !app_el) {
        return false;
    }

    pthread_mutex_lock(&g_web_ax_lock);
    bool already = (g_web_ax_pids.find(pid) != g_web_ax_pids.end());
    pthread_mutex_unlock(&g_web_ax_lock);
    if (already) {
        return true;
    }

    /* Try AXManualAccessibility first (avoids Chrome/Electron resize issues), fallback AXEnhancedUserInterface. */
    AXError err = AXUIElementSetAttributeValue(app_el, CFSTR("AXManualAccessibility"), kCFBooleanTrue);
    if (err != kAXErrorSuccess) {
        err = AXUIElementSetAttributeValue(app_el, CFSTR("AXEnhancedUserInterface"), kCFBooleanTrue);
    }

    pthread_mutex_lock(&g_web_ax_lock);
    if (g_web_ax_pids.size() > 128u) {
        g_web_ax_pids.clear();
    }
    g_web_ax_pids.insert(pid);
    pthread_mutex_unlock(&g_web_ax_lock);

    if (out_newly_activated) {
        *out_newly_activated = true;
    }
    return (err == kAXErrorSuccess);
}

struct GuiAxWalkCtx {
    const FcGuiAxQuery *query;
    bool is_secure_app;
    FcGuiRect window_bounds;
    uint32_t max_depth;
    uint32_t max_nodes;
    uint64_t deadline_us;
    bool has_filters;
    bool truncated;
    bool budget_exceeded;
    bool saw_empty_webarea;
    std::vector<FcGuiAxNode> nodes;
    std::vector<AXUIElementRef> ancestor_stack;
};

static bool gui_ax_node_matches_filters(const FcGuiAxNode &node, const FcGuiAxQuery *q) {
    if (!q) return true;
    if (q->filter_role != FC_ROLE_UNKNOWN && node.role != q->filter_role) {
        return false;
    }
    if (q->name_contains[0] != '\0') {
        bool in_name = gui_contains_ci(node.name, q->name_contains);
        bool in_val = ((node.states & FC_STATE_PASSWORD) == 0u) &&
                      gui_contains_ci(node.value, q->name_contains);
        if (!in_name && !in_val) {
            return false;
        }
    }
    if (q->identifier[0] != '\0' && !gui_equals_ci(node.identifier, q->identifier)) {
        return false;
    }
    return true;
}

static bool gui_ax_should_emit(const FcGuiAxNode &node,
                               uint16_t depth,
                               const GuiAxWalkCtx &ctx) {
    if ((node.states & FC_STATE_OFFSCREEN) != 0u && !ctx.query->include_offscreen) {
        /* Always allow root window even if window bounds had a slight mismatch. */
        if (depth > 0u) {
            return false;
        }
    }
    if (ctx.has_filters) {
        return gui_ax_node_matches_filters(node, ctx.query);
    }

    if (depth == 0u) {
        return true;
    }
    if (ctx.query->mode == FC_AX_MODE_FULL) {
        return true;
    }
    if (node.is_interactive ||
        node.role == FC_ROLE_DIALOG ||
        node.role == FC_ROLE_SHEET ||
        node.role == FC_ROLE_ALERT ||
        node.role == FC_ROLE_HEADING) {
        return true;
    }
    if (node.role == FC_ROLE_TEXT) {
        return (node.name[0] != '\0' || node.value[0] != '\0');
    }
    if (ctx.query->mode == FC_AX_MODE_COMPACT) {
        if (node.role == FC_ROLE_IMAGE ||
            node.role == FC_ROLE_TOOLBAR ||
            node.role == FC_ROLE_TABLIST ||
            node.role == FC_ROLE_MENU ||
            node.role == FC_ROLE_MENUBAR ||
            node.role == FC_ROLE_TABLE ||
            node.role == FC_ROLE_TREE ||
            node.role == FC_ROLE_LISTBOX ||
            node.role == FC_ROLE_ROW ||
            node.role == FC_ROLE_CELL) {
            return (node.name[0] != '\0' || node.identifier[0] != '\0' || node.value[0] != '\0');
        }
    }
    return false;
}

static void gui_ax_walk(AXUIElementRef el,
                        int32_t parent_idx,
                        uint16_t depth,
                        uint16_t child_index,
                        GuiAxWalkCtx &ctx) {
    if (!el || depth > ctx.max_depth) {
        return;
    }
    if (ctx.nodes.size() >= ctx.max_nodes) {
        ctx.truncated = true;
        return;
    }
    if (md_now_us() >= ctx.deadline_us) {
        ctx.budget_exceeded = true;
        ctx.truncated = true;
        return;
    }

    /* Cycle guard against malformed AX hierarchies. */
    for (AXUIElementRef anc : ctx.ancestor_stack) {
        if (CFEqual(anc, el)) {
            return;
        }
    }

    bool want_children = (depth < ctx.max_depth);
    FcGuiAxNode node;
    CFArrayRef children = NULL;
    if (!gui_extract_ax_node(el,
                             ctx.is_secure_app,
                             &ctx.window_bounds,
                             want_children,
                             false,
                             &node,
                             &children)) {
        if (children) CFRelease(children);
        return;
    }

    if (node.role == FC_ROLE_WEBAREA) {
        CFIndex ch_count = children ? CFArrayGetCount(children) : 0;
        if (ch_count == 0) {
            ctx.saw_empty_webarea = true;
        }
    }

    /* Skip entire clearly-offscreen subtrees (nonzero bounds strictly outside window). */
    bool is_scrolled_offscreen_container =
        (depth > 0u &&
         !ctx.query->include_offscreen &&
         (node.states & FC_STATE_OFFSCREEN) != 0u &&
         node.bounds.w > 1.0 &&
         node.bounds.h > 1.0 &&
         ctx.window_bounds.w > 1.0 &&
         ctx.window_bounds.h > 1.0 &&
         !gui_rect_intersects(node.bounds, ctx.window_bounds));

    int32_t next_parent_idx = parent_idx;
    if (gui_ax_should_emit(node, depth, ctx)) {
        if (ctx.nodes.size() >= ctx.max_nodes) {
            ctx.truncated = true;
            if (children) CFRelease(children);
            return;
        }
        /* Fetch AX actions only on emitted nodes to minimize Mach IPC chatter. */
        gui_populate_node_actions(el, &node);
        if (!node.is_interactive &&
            ((node.actions & (FC_ACT_PRESS | FC_ACT_SET_VALUE | FC_ACT_TOGGLE)) != 0u) &&
            node.role != FC_ROLE_WINDOW &&
            node.role != FC_ROLE_PANE &&
            node.role != FC_ROLE_GROUP &&
            node.role != FC_ROLE_WEBAREA) {
            node.is_interactive = true;
        }

        node.parent_idx = parent_idx;
        node.depth = depth;
        node.child_index = child_index;
        node.platform_ref = (void *)CFRetain(el);

        uint32_t my_idx = (uint32_t)ctx.nodes.size();
        uint32_t one_based = my_idx + 1u;
        std::snprintf(node.ref, sizeof(node.ref), "e%u", one_based);
        if (node.is_interactive &&
            (node.states & FC_STATE_OFFSCREEN) == 0u &&
            node.bounds.w >= 4.0 &&
            node.bounds.h >= 4.0) {
            node.som_id = one_based;
        } else {
            node.som_id = 0u;
        }

        ctx.nodes.push_back(node);
        next_parent_idx = (int32_t)my_idx;
    }

    if (want_children && !is_scrolled_offscreen_container && children != NULL) {
        CFArrayRef iter_children = children;
        CFArrayRef visible_override = NULL;
        CFIndex ch_count = CFArrayGetCount(children);

        /* Virtualized tables/lists/outlines with hundreds of offscreen rows: prefer visible children. */
        if (ch_count > 256 && !ctx.query->include_offscreen &&
            (node.role == FC_ROLE_TABLE ||
             node.role == FC_ROLE_TREE ||
             node.role == FC_ROLE_LISTBOX)) {
            CFTypeRef vref = NULL;
            if (AXUIElementCopyAttributeValue(el, kAXVisibleChildrenAttribute, &vref) == kAXErrorSuccess &&
                vref && CFGetTypeID(vref) == CFArrayGetTypeID() &&
                CFArrayGetCount((CFArrayRef)vref) > 0) {
                visible_override = (CFArrayRef)vref;
                iter_children = visible_override;
                ch_count = CFArrayGetCount(iter_children);
            } else if (vref) {
                CFRelease(vref);
            }
        }

        ctx.ancestor_stack.push_back(el);
        for (CFIndex i = 0; i < ch_count; ++i) {
            if (ctx.nodes.size() >= ctx.max_nodes) {
                ctx.truncated = true;
                break;
            }
            if (md_now_us() >= ctx.deadline_us) {
                ctx.budget_exceeded = true;
                ctx.truncated = true;
                break;
            }
            CFTypeRef item = CFArrayGetValueAtIndex(iter_children, i);
            if (!item || CFGetTypeID(item) != AXUIElementGetTypeID()) {
                continue;
            }
            gui_ax_walk((AXUIElementRef)item,
                        next_parent_idx,
                        (uint16_t)(depth + 1u),
                        (uint16_t)std::min<CFIndex>(i, 65535),
                        ctx);
        }
        ctx.ancestor_stack.pop_back();
        if (visible_override) CFRelease(visible_override);
    }

    if (children) {
        CFRelease(children);
    }
}

static void gui_ax_release_walk_nodes(std::vector<FcGuiAxNode> &nodes) {
    for (FcGuiAxNode &n : nodes) {
        if (n.platform_ref) {
            CFRelease((CFTypeRef)n.platform_ref);
            n.platform_ref = NULL;
        }
    }
    nodes.clear();
}

static AXUIElementRef gui_find_ax_window_for_app(AXUIElementRef app_el,
                                                 const GuiCgWindowRecord *opt_rec) {
    if (!app_el) {
        return NULL;
    }

    if (opt_rec && opt_rec->window_id != 0u) {
        CFTypeRef wins_ref = NULL;
        if (AXUIElementCopyAttributeValue(app_el, kAXWindowsAttribute, &wins_ref) == kAXErrorSuccess &&
            wins_ref && CFGetTypeID(wins_ref) == CFArrayGetTypeID()) {
            CFArrayRef wins = (CFArrayRef)wins_ref;
            CFIndex count = CFArrayGetCount(wins);
            AXUIElementRef title_match = NULL;
            AXUIElementRef first_win = NULL;

            for (CFIndex i = 0; i < count; ++i) {
                AXUIElementRef w = (AXUIElementRef)CFArrayGetValueAtIndex(wins, i);
                if (!w || CFGetTypeID(w) != AXUIElementGetTypeID()) continue;
                if (!first_win) first_win = w;

                FcGuiRect wb;
                if (ax_copy_bounds(w, &wb) &&
                    std::fabs(wb.x - opt_rec->bounds.x) <= 6.0 &&
                    std::fabs(wb.y - opt_rec->bounds.y) <= 6.0 &&
                    std::fabs(wb.w - opt_rec->bounds.w) <= 6.0 &&
                    std::fabs(wb.h - opt_rec->bounds.h) <= 6.0) {
                    CFRetain(w);
                    CFRelease(wins_ref);
                    return w;
                }
                if (!title_match && opt_rec->title[0] != '\0') {
                    char tbuf[192];
                    if (ax_copy_string_attr(w, kAXTitleAttribute, tbuf, sizeof(tbuf)) &&
                        std::strcmp(tbuf, opt_rec->title) == 0) {
                        title_match = w;
                    }
                }
            }

            AXUIElementRef chosen = title_match ? title_match : first_win;
            if (chosen) {
                CFRetain(chosen);
                CFRelease(wins_ref);
                return chosen;
            }
        }
        if (wins_ref) CFRelease(wins_ref);
    }

    CFTypeRef fw = NULL;
    if (AXUIElementCopyAttributeValue(app_el, kAXFocusedWindowAttribute, &fw) == kAXErrorSuccess &&
        fw && CFGetTypeID(fw) == AXUIElementGetTypeID()) {
        return (AXUIElementRef)fw;
    }
    if (fw) CFRelease(fw);

    CFTypeRef mw = NULL;
    if (AXUIElementCopyAttributeValue(app_el, kAXMainWindowAttribute, &mw) == kAXErrorSuccess &&
        mw && CFGetTypeID(mw) == AXUIElementGetTypeID()) {
        return (AXUIElementRef)mw;
    }
    if (mw) CFRelease(mw);

    CFTypeRef wins_ref = NULL;
    if (AXUIElementCopyAttributeValue(app_el, kAXWindowsAttribute, &wins_ref) == kAXErrorSuccess &&
        wins_ref && CFGetTypeID(wins_ref) == CFArrayGetTypeID() &&
        CFArrayGetCount((CFArrayRef)wins_ref) > 0) {
        AXUIElementRef w = (AXUIElementRef)CFArrayGetValueAtIndex((CFArrayRef)wins_ref, 0);
        if (w && CFGetTypeID(w) == AXUIElementGetTypeID()) {
            CFRetain(w);
            CFRelease(wins_ref);
            return w;
        }
    }
    if (wins_ref) CFRelease(wins_ref);
    return NULL;
}

FcGuiStatus fc_gui_platform_ax_snapshot(const FcGuiAxQuery *query, FcGuiAxTree *out_tree) {
    if (!query || !out_tree) {
        return FC_GUI_ERR_INVALID;
    }
    std::memset(out_tree, 0, sizeof(*out_tree));

    if (!AXIsProcessTrusted()) {
        return FC_GUI_ERR_PERM_AX;
    }

    uint64_t start_us = md_now_us();
    out_tree->captured_at_ms = gui_now_epoch_ms();

    uint32_t max_depth = (query->max_depth == 0u)
                             ? (uint32_t)FC_GUI_DEFAULT_AX_DEPTH
                             : std::min<uint32_t>(query->max_depth, FC_GUI_MAX_AX_DEPTH);
    uint32_t max_nodes = (query->max_nodes == 0u)
                             ? (uint32_t)FC_GUI_DEFAULT_AX_NODES
                             : std::min<uint32_t>(query->max_nodes, FC_GUI_MAX_AX_NODES);
    uint32_t budget_ms = (query->budget_ms == 0u)
                             ? (uint32_t)FC_GUI_DEFAULT_AX_BUDGET_MS
                             : std::min<uint32_t>(query->budget_ms, FC_GUI_MAX_AX_BUDGET_MS);
    uint64_t deadline_us = start_us + (uint64_t)budget_ms * 1000u;

    pid_t self_pid = getpid();
    pid_t target_pid = 0;
    uint32_t target_wid = query->window_id;
    GuiCgWindowRecord win_rec;
    bool have_win_rec = false;

    if (target_wid != 0u) {
        have_win_rec = gui_lookup_cg_window(target_wid, &win_rec);
        if (!have_win_rec) {
            return FC_GUI_ERR_NOT_FOUND;
        }
        target_pid = (pid_t)win_rec.pid;
    } else if (query->pid > 0) {
        target_pid = (pid_t)query->pid;
    } else {
        @autoreleasepool {
            NSRunningApplication *front = [[NSWorkspace sharedWorkspace] frontmostApplication];
            if (front != nil) {
                target_pid = front.processIdentifier;
            }
        }
        if (target_pid <= 0 || target_pid == self_pid) {
            FcGuiWindowList wlist;
            if (fc_gui_platform_list_windows(&wlist) == FC_GUI_OK && wlist.count > 0u) {
                target_wid = (wlist.active_window_id != 0u)
                                 ? wlist.active_window_id
                                 : wlist.items[0].window_id;
                have_win_rec = gui_lookup_cg_window(target_wid, &win_rec);
                target_pid = have_win_rec ? (pid_t)win_rec.pid : (pid_t)wlist.items[0].pid;
            }
        }
    }

    if (target_pid <= 0) {
        return FC_GUI_ERR_NOT_FOUND;
    }
    if (target_pid == self_pid) {
        return FC_GUI_ERR_INVALID;
    }

    char app_name[64];
    char bundle_id[128];
    gui_lookup_app_meta(target_pid, app_name, sizeof(app_name), bundle_id, sizeof(bundle_id));
    if (app_name[0] == '\0' && have_win_rec) {
        gui_copy_cstr(app_name, sizeof(app_name), win_rec.app_name);
    }
    bool is_secure = gui_is_secure_app(app_name, bundle_id);

    AXUIElementRef app_el = AXUIElementCreateApplication(target_pid);
    if (!app_el) {
        return FC_GUI_ERR_IO;
    }
    AXUIElementSetMessagingTimeout(app_el, 0.25f);

    bool newly_activated = false;
    bool web_ax_active = false;
    if (query->activate_web_ax && gui_is_web_ax_candidate_app(app_name, bundle_id)) {
        web_ax_active = gui_activate_web_ax_for_pid(target_pid, app_el, &newly_activated);
        if (newly_activated) {
            uint32_t settle = std::min<uint32_t>(120u, budget_ms / 3u);
            gui_sleep_ms(settle);
        }
    }

    AXUIElementRef root_el = gui_find_ax_window_for_app(app_el, have_win_rec ? &win_rec : NULL);
    bool root_is_app = false;
    if (!root_el) {
        root_el = (AXUIElementRef)CFRetain(app_el);
        root_is_app = true;
    } else {
        AXUIElementSetMessagingTimeout(root_el, 0.25f);
    }

    FcGuiRect wbounds;
    std::memset(&wbounds, 0, sizeof(wbounds));
    if (!root_is_app && ax_copy_bounds(root_el, &wbounds)) {
        /* Live AX window bounds acquired. */
    } else if (have_win_rec) {
        wbounds = win_rec.bounds;
    }

    char wtitle[192];
    wtitle[0] = '\0';
    if (!root_is_app) {
        (void)ax_copy_string_attr(root_el, kAXTitleAttribute, wtitle, sizeof(wtitle));
    }
    if (wtitle[0] == '\0' && have_win_rec) {
        gui_copy_cstr(wtitle, sizeof(wtitle), win_rec.title);
    }
    if (target_wid == 0u) {
        target_wid = gui_match_cg_window_id(target_pid, &wbounds, wtitle, false, 0.0, 0.0, true);
    }

    GuiAxWalkCtx ctx;
    ctx.query = query;
    ctx.is_secure_app = is_secure;
    ctx.window_bounds = wbounds;
    ctx.max_depth = max_depth;
    ctx.max_nodes = max_nodes;
    ctx.deadline_us = deadline_us;
    ctx.has_filters = (query->filter_role != FC_ROLE_UNKNOWN ||
                       query->name_contains[0] != '\0' ||
                       query->identifier[0] != '\0');
    ctx.truncated = false;
    ctx.budget_exceeded = false;
    ctx.saw_empty_webarea = false;
    ctx.nodes.reserve(std::min<uint32_t>(max_nodes, 128u));

    gui_ax_walk(root_el, -1, 0u, 0u, ctx);

    /* Fallback dormant web-AX activation if an unrecognized Electron/WebKit app exposed an empty AXWebArea. */
    if (query->activate_web_ax && !web_ax_active && ctx.saw_empty_webarea &&
        md_now_us() + 80000u < deadline_us) {
        bool retry_new = false;
        web_ax_active = gui_activate_web_ax_for_pid(target_pid, app_el, &retry_new);
        if (retry_new) {
            gui_sleep_ms(std::min<uint32_t>(100u, budget_ms / 4u));
            gui_ax_release_walk_nodes(ctx.nodes);
            ctx.truncated = false;
            ctx.budget_exceeded = false;
            ctx.saw_empty_webarea = false;
            gui_ax_walk(root_el, -1, 0u, 0u, ctx);
        }
    }

    CFRelease(root_el);
    CFRelease(app_el);

    out_tree->window_id = target_wid;
    out_tree->pid = (int32_t)target_pid;
    gui_copy_cstr(out_tree->app_name, sizeof(out_tree->app_name), app_name);
    gui_copy_cstr(out_tree->window_title, sizeof(out_tree->window_title), wtitle);
    out_tree->window_bounds = wbounds;
    out_tree->truncated = ctx.truncated;
    out_tree->budget_exceeded = ctx.budget_exceeded;
    out_tree->web_ax_activated = web_ax_active;

    if (!ctx.nodes.empty()) {
        size_t n = ctx.nodes.size();
        FcGuiAxNode *arr = (FcGuiAxNode *)std::calloc(n, sizeof(FcGuiAxNode));
        if (!arr) {
            gui_ax_release_walk_nodes(ctx.nodes);
            return FC_GUI_ERR_NOMEM;
        }
        std::memcpy(arr, ctx.nodes.data(), n * sizeof(FcGuiAxNode));
        out_tree->nodes = arr;
        out_tree->count = (uint32_t)n;
        out_tree->capacity = (uint32_t)n;
    }

    if (md_now_us() < deadline_us) {
        (void)fc_gui_platform_detect_modals(target_wid, &out_tree->modals);
    }

    out_tree->elapsed_ms = (uint32_t)((md_now_us() - start_us) / 1000u);
    return FC_GUI_OK;
}

FcGuiStatus fc_gui_platform_ax_at_point(double host_x,
                                        double host_y,
                                        FcGuiAxNode *out_node,
                                        uint32_t *out_window_id) {
    if (!out_node) {
        return FC_GUI_ERR_INVALID;
    }
    std::memset(out_node, 0, sizeof(*out_node));
    out_node->parent_idx = -1;
    if (out_window_id) {
        *out_window_id = 0u;
    }

    if (!AXIsProcessTrusted()) {
        return FC_GUI_ERR_PERM_AX;
    }

    AXUIElementRef sys = AXUIElementCreateSystemWide();
    if (!sys) {
        return FC_GUI_ERR_IO;
    }
    AXUIElementSetMessagingTimeout(sys, 0.25f);

    AXUIElementRef hit = NULL;
    AXError err = AXUIElementCopyElementAtPosition(sys, (float)host_x, (float)host_y, &hit);
    CFRelease(sys);
    if (err != kAXErrorSuccess || !hit) {
        if (hit) CFRelease(hit);
        if (err == kAXErrorAPIDisabled) return FC_GUI_ERR_PERM_AX;
        if (err == kAXErrorCannotComplete) return FC_GUI_ERR_TIMEOUT;
        return FC_GUI_ERR_NOT_FOUND;
    }

    pid_t hit_pid = 0;
    if (AXUIElementGetPid(hit, &hit_pid) != kAXErrorSuccess ||
        hit_pid <= 0 ||
        hit_pid == getpid()) {
        CFRelease(hit);
        return FC_GUI_ERR_NOT_FOUND;
    }

    AXUIElementSetMessagingTimeout(hit, 0.25f);
    char app_name[64];
    char bundle_id[128];
    gui_lookup_app_meta(hit_pid, app_name, sizeof(app_name), bundle_id, sizeof(bundle_id));
    bool is_secure = gui_is_secure_app(app_name, bundle_id);

    if (!gui_extract_ax_node(hit, is_secure, NULL, false, true, out_node, NULL)) {
        CFRelease(hit);
        return FC_GUI_ERR_NOT_FOUND;
    }
    out_node->platform_ref = (void *)hit; /* Ownership transferred to out_node. */

    if (out_window_id) {
        FcGuiRect wbounds;
        bool has_wb = false;
        char wtitle[192];
        wtitle[0] = '\0';
        CFTypeRef wref = NULL;
        if (AXUIElementCopyAttributeValue(hit, kAXWindowAttribute, &wref) == kAXErrorSuccess &&
            wref && CFGetTypeID(wref) == AXUIElementGetTypeID()) {
            has_wb = ax_copy_bounds((AXUIElementRef)wref, &wbounds);
            (void)ax_copy_string_attr((AXUIElementRef)wref, kAXTitleAttribute, wtitle, sizeof(wtitle));
        }
        if (wref) CFRelease(wref);
        *out_window_id = gui_match_cg_window_id(hit_pid,
                                                has_wb ? &wbounds : NULL,
                                                wtitle,
                                                true,
                                                host_x,
                                                host_y,
                                                true);
    }

    return FC_GUI_OK;
}

void fc_gui_platform_ax_release_ref(void *platform_ref) {
    if (platform_ref) {
        CFRelease((CFTypeRef)platform_ref);
    }
}

FcGuiStatus fc_gui_platform_ax_validate_ref(const FcGuiAxNode *node,
                                            FcGuiRect *out_live_bounds,
                                            uint32_t *out_live_states) {
    if (!node) {
        return FC_GUI_ERR_INVALID;
    }
    if (!AXIsProcessTrusted()) {
        return FC_GUI_ERR_PERM_AX;
    }
    if (!node->platform_ref) {
        return FC_GUI_ERR_STALE_REF;
    }

    AXUIElementRef el = (AXUIElementRef)node->platform_ref;
    if (CFGetTypeID(el) != AXUIElementGetTypeID()) {
        return FC_GUI_ERR_STALE_REF;
    }

    pid_t pid = 0;
    if (AXUIElementGetPid(el, &pid) != kAXErrorSuccess ||
        pid <= 0 ||
        pid == getpid() ||
        kill(pid, 0) != 0) {
        return FC_GUI_ERR_STALE_REF;
    }

    AXUIElementSetMessagingTimeout(el, 0.25f);

    CFStringRef keys[8] = {
        kAXRoleAttribute,
        kAXPositionAttribute,
        kAXSizeAttribute,
        kAXEnabledAttribute,
        kAXFocusedAttribute,
        kAXSelectedAttribute,
        kAXExpandedAttribute,
        kAXModalAttribute
    };
    CFArrayRef karr = CFArrayCreate(kCFAllocatorDefault,
                                    (const void **)keys,
                                    8,
                                    &kCFTypeArrayCallBacks);
    if (!karr) {
        return FC_GUI_ERR_NOMEM;
    }

    CFArrayRef vals = NULL;
    AXError err = AXUIElementCopyMultipleAttributeValues(el, karr, 0, &vals);
    CFRelease(karr);

    if (err != kAXErrorSuccess || !vals || CFArrayGetCount(vals) < 8) {
        if (vals) CFRelease(vals);
        if (err == kAXErrorAPIDisabled) return FC_GUI_ERR_PERM_AX;
        return FC_GUI_ERR_STALE_REF;
    }

    AXError item_err = kAXErrorSuccess;
    CFTypeRef v_role = CFArrayGetValueAtIndex(vals, 0);
    if (ax_val_is_error(v_role, &item_err)) {
        CFRelease(vals);
        return FC_GUI_ERR_STALE_REF;
    }

    char live_role[48];
    if (!ax_val_to_cstr(v_role, live_role, sizeof(live_role)) ||
        (node->raw_role[0] != '\0' && !gui_equals_ci(live_role, node->raw_role))) {
        CFRelease(vals);
        return FC_GUI_ERR_STALE_REF;
    }

    FcGuiRect live_bounds = node->bounds;
    CGPoint pt = CGPointZero;
    CGSize sz = CGSizeZero;
    bool has_pos = ax_val_to_point(CFArrayGetValueAtIndex(vals, 1), &pt);
    bool has_sz = ax_val_to_size(CFArrayGetValueAtIndex(vals, 2), &sz);
    if (has_pos && has_sz) {
        live_bounds.x = (double)pt.x;
        live_bounds.y = (double)pt.y;
        live_bounds.w = std::max(0.0, (double)sz.width);
        live_bounds.h = std::max(0.0, (double)sz.height);
    }

    uint32_t live_states = (node->states & (FC_STATE_PASSWORD | FC_STATE_READONLY));
    bool b = false;
    if (ax_val_to_bool(CFArrayGetValueAtIndex(vals, 3), &b)) {
        if (b) live_states |= FC_STATE_ENABLED;
    } else {
        live_states |= FC_STATE_ENABLED;
    }
    if (ax_val_to_bool(CFArrayGetValueAtIndex(vals, 4), &b) && b) live_states |= FC_STATE_FOCUSED;
    if (ax_val_to_bool(CFArrayGetValueAtIndex(vals, 5), &b) && b) live_states |= FC_STATE_SELECTED;
    if (ax_val_to_bool(CFArrayGetValueAtIndex(vals, 6), &b) && b) live_states |= FC_STATE_EXPANDED;
    if (ax_val_to_bool(CFArrayGetValueAtIndex(vals, 7), &b) && b) live_states |= FC_STATE_MODAL;
    if (live_bounds.w <= 0.5 || live_bounds.h <= 0.5) {
        live_states |= FC_STATE_OFFSCREEN;
    }

    CFRelease(vals);

    if (out_live_bounds) *out_live_bounds = live_bounds;
    if (out_live_states) *out_live_states = live_states;
    return FC_GUI_OK;
}

static FcGuiStatus gui_ax_error_to_status(AXError err) {
    switch (err) {
        case kAXErrorSuccess:
            return FC_GUI_OK;
        case kAXErrorInvalidUIElement:
            return FC_GUI_ERR_STALE_REF;
        case kAXErrorAPIDisabled:
            return FC_GUI_ERR_PERM_AX;
        case kAXErrorActionUnsupported:
        case kAXErrorAttributeUnsupported:
        case kAXErrorIllegalArgument:
        case kAXErrorNotImplemented:
        case kAXErrorParameterizedAttributeUnsupported:
            return FC_GUI_ERR_NOT_ACTIONABLE;
        case kAXErrorCannotComplete:
            return FC_GUI_ERR_TIMEOUT;
        default:
            return FC_GUI_ERR_IO;
    }
}

FcGuiStatus fc_gui_platform_ax_perform(const FcGuiAxNode *node,
                                       const char *action_name,
                                       const char *opt_value_utf8,
                                       size_t opt_value_len,
                                       char method_used[32]) {
    if (method_used) {
        method_used[0] = '\0';
    }
    if (!node || !action_name || action_name[0] == '\0') {
        return FC_GUI_ERR_INVALID;
    }
    if (!AXIsProcessTrusted()) {
        return FC_GUI_ERR_PERM_AX;
    }
    if (!node->platform_ref) {
        return FC_GUI_ERR_STALE_REF;
    }

    AXUIElementRef el = (AXUIElementRef)node->platform_ref;
    if (CFGetTypeID(el) != AXUIElementGetTypeID()) {
        return FC_GUI_ERR_STALE_REF;
    }

    pid_t pid = 0;
    if (AXUIElementGetPid(el, &pid) != kAXErrorSuccess ||
        pid <= 0 ||
        pid == getpid() ||
        kill(pid, 0) != 0) {
        return FC_GUI_ERR_STALE_REF;
    }

    AXUIElementSetMessagingTimeout(el, 0.25f);

    if (gui_equals_ci(action_name, "get_value")) {
        if ((node->states & FC_STATE_PASSWORD) != 0u) {
            return FC_GUI_ERR_SECURE_FIELD;
        }
        return FC_GUI_ERR_UNSUPPORTED;
    }

    if (gui_equals_ci(action_name, "set_value")) {
        if (!opt_value_utf8 && opt_value_len > 0u) {
            return FC_GUI_ERR_INVALID;
        }
        Boolean settable = false;
        AXError serr = AXUIElementIsAttributeSettable(el, kAXValueAttribute, &settable);
        if (serr != kAXErrorSuccess) {
            return gui_ax_error_to_status(serr);
        }
        if (!settable) {
            return FC_GUI_ERR_NOT_ACTIONABLE;
        }
        CFStringRef cf_val = CFStringCreateWithBytes(
            kCFAllocatorDefault,
            (const UInt8 *)(opt_value_utf8 ? opt_value_utf8 : ""),
            (CFIndex)opt_value_len,
            kCFStringEncodingUTF8,
            false);
        if (!cf_val) {
            return FC_GUI_ERR_INVALID;
        }
        AXError err = AXUIElementSetAttributeValue(el, kAXValueAttribute, cf_val);
        CFRelease(cf_val);
        /* Never read back kAXValueAttribute on password fields. */
        if (err == kAXErrorSuccess && method_used) {
            gui_copy_cstr(method_used, 32u, "ax_set_value");
        }
        return gui_ax_error_to_status(err);
    }

    if (gui_equals_ci(action_name, "focus")) {
        AXError err = AXUIElementSetAttributeValue(el, kAXFocusedAttribute, kCFBooleanTrue);
        if (err == kAXErrorSuccess && method_used) {
            gui_copy_cstr(method_used, 32u, "ax_focus");
        }
        return gui_ax_error_to_status(err);
    }

    if (gui_equals_ci(action_name, "raise")) {
        AXError err = AXUIElementPerformAction(el, kAXRaiseAction);
        if (err == kAXErrorSuccess && method_used) {
            gui_copy_cstr(method_used, 32u, "ax_raise");
        }
        return gui_ax_error_to_status(err);
    }

    if (gui_equals_ci(action_name, "show_menu") || gui_equals_ci(action_name, "right_click")) {
        AXError err = AXUIElementPerformAction(el, kAXShowMenuAction);
        if (err == kAXErrorSuccess && method_used) {
            gui_copy_cstr(method_used, 32u, "ax_show_menu");
        }
        return gui_ax_error_to_status(err);
    }

    if (gui_equals_ci(action_name, "confirm")) {
        AXError err = AXUIElementPerformAction(el, kAXConfirmAction);
        if (err == kAXErrorSuccess && method_used) {
            gui_copy_cstr(method_used, 32u, "ax_confirm");
        }
        return gui_ax_error_to_status(err);
    }

    if (gui_equals_ci(action_name, "select")) {
        Boolean can_sel = false;
        if (AXUIElementIsAttributeSettable(el, kAXSelectedAttribute, &can_sel) == kAXErrorSuccess &&
            can_sel) {
            AXError serr = AXUIElementSetAttributeValue(el, kAXSelectedAttribute, kCFBooleanTrue);
            if (serr == kAXErrorSuccess) {
                if (method_used) gui_copy_cstr(method_used, 32u, "ax_select");
                return FC_GUI_OK;
            }
        }
        AXError perr = AXUIElementPerformAction(el, kAXPickAction);
        if (perr == kAXErrorSuccess) {
            if (method_used) gui_copy_cstr(method_used, 32u, "ax_pick");
            return FC_GUI_OK;
        }
        perr = AXUIElementPerformAction(el, kAXPressAction);
        if (perr == kAXErrorSuccess && method_used) {
            gui_copy_cstr(method_used, 32u, "ax_press");
        }
        return gui_ax_error_to_status(perr);
    }

    if (gui_equals_ci(action_name, "expand")) {
        Boolean can_exp = false;
        if (AXUIElementIsAttributeSettable(el, kAXDisclosingAttribute, &can_exp) == kAXErrorSuccess &&
            can_exp) {
            AXError derr = AXUIElementSetAttributeValue(el, kAXDisclosingAttribute, kCFBooleanTrue);
            if (derr == kAXErrorSuccess) {
                if (method_used) gui_copy_cstr(method_used, 32u, "ax_expand");
                return FC_GUI_OK;
            }
        }
        if (AXUIElementIsAttributeSettable(el, kAXExpandedAttribute, &can_exp) == kAXErrorSuccess &&
            can_exp) {
            AXError eerr = AXUIElementSetAttributeValue(el, kAXExpandedAttribute, kCFBooleanTrue);
            if (eerr == kAXErrorSuccess) {
                if (method_used) gui_copy_cstr(method_used, 32u, "ax_expand");
                return FC_GUI_OK;
            }
        }
        AXError perr = AXUIElementPerformAction(el, kAXPressAction);
        if (perr == kAXErrorSuccess && method_used) {
            gui_copy_cstr(method_used, 32u, "ax_press");
        }
        return gui_ax_error_to_status(perr);
    }

    if (gui_equals_ci(action_name, "press") ||
        gui_equals_ci(action_name, "click") ||
        gui_equals_ci(action_name, "toggle")) {
        AXError err = AXUIElementPerformAction(el, kAXPressAction);
        if (err == kAXErrorSuccess) {
            if (method_used) gui_copy_cstr(method_used, 32u, "ax_press");
            return FC_GUI_OK;
        }
        if (err == kAXErrorActionUnsupported) {
            AXError cerr = AXUIElementPerformAction(el, kAXConfirmAction);
            if (cerr == kAXErrorSuccess) {
                if (method_used) gui_copy_cstr(method_used, 32u, "ax_confirm");
                return FC_GUI_OK;
            }
            AXError pkerr = AXUIElementPerformAction(el, kAXPickAction);
            if (pkerr == kAXErrorSuccess) {
                if (method_used) gui_copy_cstr(method_used, 32u, "ax_pick");
                return FC_GUI_OK;
            }
        }
        return gui_ax_error_to_status(err);
    }

    /* Allow passing raw AX action names directly (e.g. "AXScrollToVisible"). */
    if (std::strncmp(action_name, "AX", 2) == 0) {
        CFStringRef cf_act = CFStringCreateWithCString(kCFAllocatorDefault,
                                                       action_name,
                                                       kCFStringEncodingUTF8);
        if (!cf_act) return FC_GUI_ERR_INVALID;
        AXError err = AXUIElementPerformAction(el, cf_act);
        CFRelease(cf_act);
        if (err == kAXErrorSuccess && method_used) {
            gui_copy_cstr(method_used, 32u, "ax_action");
        }
        return gui_ax_error_to_status(err);
    }

    return FC_GUI_ERR_NOT_ACTIONABLE;
}

/* =========================================================================
 * Direct Host-Coordinate Input, Focus, Clipboard, Wake, And Shutdown
 * ========================================================================= */

FcGuiStatus fc_gui_platform_focus_window(uint32_t window_id, bool raise_window) {
    if (window_id == 0u) {
        return FC_GUI_ERR_INVALID;
    }

    GuiCgWindowRecord rec;
    if (!gui_lookup_cg_window(window_id, &rec)) {
        return FC_GUI_ERR_NOT_FOUND;
    }
    if ((pid_t)rec.pid == getpid()) {
        return FC_GUI_OK;
    }

    if (raise_window) {
        MdStatus st = md_macos_focus_window(window_id);
        return gui_md_status(st);
    }

    @autoreleasepool {
        NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:(pid_t)rec.pid];
        if (app != nil) {
            [app activateWithOptions:(NSApplicationActivationOptions)0];
        }
    }
    return FC_GUI_OK;
}

static FcGuiStatus gui_post_mouse_event_locked(CGEventType ev_type,
                                               CGPoint pt,
                                               CGMouseButton cg_btn,
                                               uint8_t click_count,
                                               uint8_t modifiers,
                                               bool warp_first) {
    if (warp_first) {
        (void)CGAssociateMouseAndMouseCursorPosition(true);
        (void)CGWarpMouseCursorPosition(pt);
    }

    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    if (src) {
        CGEventSourceSetLocalEventsSuppressionInterval(src, 0.0);
    }
    CGEventRef ev = CGEventCreateMouseEvent(src, ev_type, pt, cg_btn);
    if (src) CFRelease(src);
    if (!ev) {
        return FC_GUI_ERR_IO;
    }

    if (click_count > 0u) {
        CGEventSetIntegerValueField(ev, kCGMouseEventClickState, (int64_t)click_count);
    }
    if (modifiers != 0u) {
        CGEventSetFlags(ev, gui_mods_to_cg_flags(modifiers));
    }

    CGEventPost(kCGHIDEventTap, ev);
    CFRelease(ev);
    return FC_GUI_OK;
}

FcGuiStatus fc_gui_platform_mouse_move(double host_x, double host_y) {
    if (!AXIsProcessTrusted()) {
        return FC_GUI_ERR_PERM_AX;
    }
    pthread_mutex_lock(&g_gui_input_lock);
    CGPoint pt = CGPointMake(host_x, host_y);
    CGEventType ev_type = kCGEventMouseMoved;
    CGMouseButton cg_btn = kCGMouseButtonLeft;
    bool warp = (g_gui_held_buttons == 0u);
    if ((g_gui_held_buttons & gui_button_mask(MD_BTN_LEFT)) != 0u) {
        ev_type = kCGEventLeftMouseDragged;
        cg_btn = kCGMouseButtonLeft;
    } else if ((g_gui_held_buttons & gui_button_mask(MD_BTN_RIGHT)) != 0u) {
        ev_type = kCGEventRightMouseDragged;
        cg_btn = kCGMouseButtonRight;
    } else if ((g_gui_held_buttons & gui_button_mask(MD_BTN_MIDDLE)) != 0u) {
        ev_type = kCGEventOtherMouseDragged;
        cg_btn = kCGMouseButtonCenter;
    }
    FcGuiStatus st = gui_post_mouse_event_locked(ev_type, pt, cg_btn, 0u, 0u, warp);
    pthread_mutex_unlock(&g_gui_input_lock);
    return st;
}

FcGuiStatus fc_gui_platform_mouse_button(double host_x,
                                         double host_y,
                                         uint8_t button,
                                         bool is_down,
                                         uint8_t click_count,
                                         uint8_t modifiers) {
    if (!AXIsProcessTrusted()) {
        return FC_GUI_ERR_PERM_AX;
    }

    uint8_t btn = (button == MD_BTN_NONE) ? MD_BTN_LEFT : button;
    uint8_t clicks = (click_count == 0u) ? 1u : click_count;
    CGPoint pt = CGPointMake(host_x, host_y);

    CGEventType ev_type = kCGEventLeftMouseDown;
    CGMouseButton cg_btn = kCGMouseButtonLeft;
    if (btn == MD_BTN_RIGHT) {
        ev_type = is_down ? kCGEventRightMouseDown : kCGEventRightMouseUp;
        cg_btn = kCGMouseButtonRight;
    } else if (btn == MD_BTN_MIDDLE) {
        ev_type = is_down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;
        cg_btn = kCGMouseButtonCenter;
    } else {
        ev_type = is_down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp;
        cg_btn = kCGMouseButtonLeft;
    }

    pthread_mutex_lock(&g_gui_input_lock);
    if (is_down && clicks <= 1u && g_gui_held_buttons == 0u) {
        (void)gui_post_mouse_event_locked(kCGEventMouseMoved, pt, kCGMouseButtonLeft, 0u, 0u, true);
    }
    if (is_down) {
        g_gui_held_buttons |= gui_button_mask(btn);
    } else {
        g_gui_held_buttons &= ~gui_button_mask(btn);
    }
    FcGuiStatus st = gui_post_mouse_event_locked(ev_type, pt, cg_btn, clicks, modifiers, false);
    pthread_mutex_unlock(&g_gui_input_lock);
    return st;
}

FcGuiStatus fc_gui_platform_mouse_drag(double from_x,
                                       double from_y,
                                       double to_x,
                                       double to_y,
                                       uint8_t button,
                                       uint32_t duration_ms,
                                       uint8_t modifiers) {
    if (!AXIsProcessTrusted()) {
        return FC_GUI_ERR_PERM_AX;
    }

    uint8_t btn = (button == MD_BTN_NONE) ? MD_BTN_LEFT : button;
    uint32_t dur = (duration_ms == 0u) ? 180u : std::min<uint32_t>(duration_ms, 5000u);
    uint32_t steps = std::max<uint32_t>(4u, std::min<uint32_t>(60u, dur / 12u));
    uint32_t step_ms = std::max<uint32_t>(4u, dur / steps);

    CGEventType down_type = kCGEventLeftMouseDown;
    CGEventType drag_type = kCGEventLeftMouseDragged;
    CGEventType up_type = kCGEventLeftMouseUp;
    CGMouseButton cg_btn = kCGMouseButtonLeft;
    if (btn == MD_BTN_RIGHT) {
        down_type = kCGEventRightMouseDown;
        drag_type = kCGEventRightMouseDragged;
        up_type = kCGEventRightMouseUp;
        cg_btn = kCGMouseButtonRight;
    } else if (btn == MD_BTN_MIDDLE) {
        down_type = kCGEventOtherMouseDown;
        drag_type = kCGEventOtherMouseDragged;
        up_type = kCGEventOtherMouseUp;
        cg_btn = kCGMouseButtonCenter;
    }

    CGPoint start_pt = CGPointMake(from_x, from_y);
    CGPoint end_pt = CGPointMake(to_x, to_y);

    pthread_mutex_lock(&g_gui_input_lock);
    (void)gui_post_mouse_event_locked(kCGEventMouseMoved, start_pt, kCGMouseButtonLeft, 0u, 0u, true);
    g_gui_held_buttons |= gui_button_mask(btn);
    FcGuiStatus st = gui_post_mouse_event_locked(down_type, start_pt, cg_btn, 1u, modifiers, false);
    pthread_mutex_unlock(&g_gui_input_lock);
    if (st != FC_GUI_OK) {
        return st;
    }

    gui_sleep_ms(12u);

    for (uint32_t i = 1u; i <= steps; ++i) {
        double t = (double)i / (double)steps;
        CGPoint cur_pt = CGPointMake(from_x + (to_x - from_x) * t,
                                     from_y + (to_y - from_y) * t);
        pthread_mutex_lock(&g_gui_input_lock);
        (void)gui_post_mouse_event_locked(drag_type, cur_pt, cg_btn, 0u, modifiers, false);
        pthread_mutex_unlock(&g_gui_input_lock);
        gui_sleep_ms(step_ms);
    }

    pthread_mutex_lock(&g_gui_input_lock);
    g_gui_held_buttons &= ~gui_button_mask(btn);
    st = gui_post_mouse_event_locked(up_type, end_pt, cg_btn, 1u, modifiers, false);
    pthread_mutex_unlock(&g_gui_input_lock);
    return st;
}

FcGuiStatus fc_gui_platform_scroll(double host_x,
                                   double host_y,
                                   bool has_point,
                                   int32_t dx_px,
                                   int32_t dy_px,
                                   uint8_t modifiers) {
    if (!AXIsProcessTrusted()) {
        return FC_GUI_ERR_PERM_AX;
    }
    if (has_point) {
        FcGuiStatus mst = fc_gui_platform_mouse_move(host_x, host_y);
        if (mst != FC_GUI_OK) {
            return mst;
        }
    }
    MdScrollEvent ev;
    ev.dx_px = dx_px;
    ev.dy_px = dy_px;
    ev.modifiers = gui_resolve_mods(modifiers);
    ev.phase = 0u;
    return gui_md_status(md_macos_inject_scroll(&ev));
}

FcGuiStatus fc_gui_platform_key_combo(uint16_t mac_keycode, uint8_t modifiers) {
    if (!AXIsProcessTrusted()) {
        return FC_GUI_ERR_PERM_AX;
    }
    uint8_t resolved_mods = gui_resolve_mods(modifiers);
    MdKeyEvent down;
    down.mac_keycode = mac_keycode;
    down.is_down = 1u;
    down.modifiers = resolved_mods;
    MdStatus st1 = md_macos_inject_key(&down);
    if (st1 != MD_OK) {
        return gui_md_status(st1);
    }
    gui_sleep_ms(8u);
    MdKeyEvent up;
    up.mac_keycode = mac_keycode;
    up.is_down = 0u;
    up.modifiers = resolved_mods;
    return gui_md_status(md_macos_inject_key(&up));
}

static FcGuiStatus gui_paste_concealed_preserve_clipboard(const char *utf8, size_t len) {
    if (!utf8 || len == 0u) {
        return FC_GUI_ERR_INVALID;
    }
    pthread_mutex_lock(&g_gui_paste_lock);
    FcGuiStatus st = FC_GUI_OK;
    @autoreleasepool {
        NSString *str = [[NSString alloc] initWithBytes:utf8
                                                 length:len
                                               encoding:NSUTF8StringEncoding];
        if (!str) {
            st = FC_GUI_ERR_INVALID;
        } else {
            NSPasteboard *pb = [NSPasteboard generalPasteboard];
            NSString *prev_str = [pb stringForType:NSPasteboardTypeString];
            NSData *prev_png = [pb dataForType:NSPasteboardTypePNG];

            [pb clearContents];
            [pb setString:str forType:NSPasteboardTypeString];
            [pb setData:[NSData data] forType:@"org.nspasteboard.TransientType"];
            [pb setData:[NSData data] forType:@"org.nspasteboard.AutoGeneratedType"];
            [pb setData:[NSData data] forType:@"org.nspasteboard.ConcealedType"];

            st = fc_gui_platform_key_combo((uint16_t)kVK_ANSI_V, MD_MOD_CMD);
            gui_sleep_ms(80u);

            [pb clearContents];
            if (prev_png != nil) {
                [pb setData:prev_png forType:NSPasteboardTypePNG];
            }
            if (prev_str != nil) {
                [pb setString:prev_str forType:NSPasteboardTypeString];
            }
        }
    }
    pthread_mutex_unlock(&g_gui_paste_lock);
    return st;
}

static FcGuiStatus gui_type_keystrokes_segments(const char *utf8, size_t len) {
    size_t seg_start = 0u;
    for (size_t i = 0u; i < len; ++i) {
        char ch = utf8[i];
        if (ch == '\n' || ch == '\r' || ch == '\t') {
            if (i > seg_start) {
                MdStatus st = md_macos_inject_text(utf8 + seg_start, i - seg_start);
                if (st != MD_OK) return gui_md_status(st);
            }
            if (ch == '\r') {
                if (i + 1u < len && utf8[i + 1u] == '\n') {
                    ++i;
                }
                FcGuiStatus kst = fc_gui_platform_key_combo((uint16_t)kVK_Return, 0u);
                if (kst != FC_GUI_OK) return kst;
            } else if (ch == '\n') {
                FcGuiStatus kst = fc_gui_platform_key_combo((uint16_t)kVK_Return, 0u);
                if (kst != FC_GUI_OK) return kst;
            } else {
                FcGuiStatus kst = fc_gui_platform_key_combo((uint16_t)kVK_Tab, 0u);
                if (kst != FC_GUI_OK) return kst;
            }
            seg_start = i + 1u;
        }
    }
    if (len > seg_start) {
        MdStatus st = md_macos_inject_text(utf8 + seg_start, len - seg_start);
        if (st != MD_OK) return gui_md_status(st);
    }
    return FC_GUI_OK;
}

FcGuiStatus fc_gui_platform_type_text(const char *utf8,
                                      size_t len,
                                      FcGuiTextMethod method,
                                      bool sensitive,
                                      char method_used[32]) {
    if (method_used) {
        method_used[0] = '\0';
    }
    if (!utf8 || len == 0u) {
        return FC_GUI_ERR_INVALID;
    }
    if (!AXIsProcessTrusted()) {
        return FC_GUI_ERR_PERM_AX;
    }
    if (method == FC_TEXT_AX_VALUE) {
        return FC_GUI_ERR_UNSUPPORTED;
    }

    bool use_paste = (method == FC_TEXT_PASTE);
    if (method == FC_TEXT_AUTO) {
        bool multiline_or_unicode = false;
        for (size_t i = 0u; i < len; ++i) {
            unsigned char b = (unsigned char)utf8[i];
            if (b >= 0x80u || b == '\n' || b == '\r' || b == '\t') {
                multiline_or_unicode = true;
                break;
            }
        }
        use_paste = (len > 24u || multiline_or_unicode);
    }

    if (use_paste) {
        FcGuiStatus st = sensitive
                             ? gui_paste_concealed_preserve_clipboard(utf8, len)
                             : gui_md_status(md_macos_paste_text_preserve_clipboard(utf8, len));
        if (st == FC_GUI_OK && method_used) {
            gui_copy_cstr(method_used, 32u, sensitive ? "paste_concealed" : "paste");
        }
        return st;
    }

    FcGuiStatus st = gui_type_keystrokes_segments(utf8, len);
    if (st == FC_GUI_OK && method_used) {
        gui_copy_cstr(method_used, 32u, "keystrokes");
    }
    return st;
}

FcGuiStatus fc_gui_platform_clipboard_get(char **out_utf8, size_t *out_len) {
    if (!out_utf8 || !out_len) {
        return FC_GUI_ERR_INVALID;
    }
    *out_utf8 = NULL;
    *out_len = 0u;

    size_t cap = 65536u;
    for (int attempt = 0; attempt < 2; ++attempt) {
        char *buf = (char *)std::malloc(cap);
        if (!buf) {
            return FC_GUI_ERR_NOMEM;
        }
        size_t got = 0u;
        MdStatus st = md_macos_get_clipboard_text(buf, cap, &got);
        if (st == MD_OK) {
            *out_utf8 = buf;
            *out_len = got;
            return FC_GUI_OK;
        }
        std::free(buf);
        if (st == MD_ERR_BUFFER_TOO_SMALL && attempt == 0) {
            cap = 1024u * 1024u;
            continue;
        }
        return gui_md_status(st);
    }
    return FC_GUI_ERR_IO;
}

FcGuiStatus fc_gui_platform_clipboard_set(const char *utf8, size_t len) {
    if (!utf8 && len > 0u) {
        return FC_GUI_ERR_INVALID;
    }
    const char *src = utf8 ? utf8 : "";
    return gui_md_status(md_macos_set_clipboard_text(src, len));
}

void fc_gui_platform_wake_display(void) {
    md_macos_wake_display();
}

void fc_gui_platform_release_held_inputs(void) {
    pthread_mutex_lock(&g_gui_input_lock);
    if (g_gui_held_buttons != 0u) {
        double cx = 0.0;
        double cy = 0.0;
        (void)fc_gui_platform_get_cursor_host(&cx, &cy);
        CGPoint pt = CGPointMake(cx, cy);
        if ((g_gui_held_buttons & gui_button_mask(MD_BTN_LEFT)) != 0u) {
            (void)gui_post_mouse_event_locked(kCGEventLeftMouseUp, pt, kCGMouseButtonLeft, 1u, 0u, false);
        }
        if ((g_gui_held_buttons & gui_button_mask(MD_BTN_RIGHT)) != 0u) {
            (void)gui_post_mouse_event_locked(kCGEventRightMouseUp, pt, kCGMouseButtonRight, 1u, 0u, false);
        }
        if ((g_gui_held_buttons & gui_button_mask(MD_BTN_MIDDLE)) != 0u) {
            (void)gui_post_mouse_event_locked(kCGEventOtherMouseUp, pt, kCGMouseButtonCenter, 1u, 0u, false);
        }
        g_gui_held_buttons = 0u;
    }
    pthread_mutex_unlock(&g_gui_input_lock);
    md_macos_release_held_inputs();
}

void fc_gui_platform_shutdown(void) {
    fc_gui_platform_release_held_inputs();
    pthread_mutex_lock(&g_web_ax_lock);
    g_web_ax_pids.clear();
    pthread_mutex_unlock(&g_web_ax_lock);
}
