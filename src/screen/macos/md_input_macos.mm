#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include "md_platform_internal.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <pthread.h>
#include <set>
#include <time.h>
#include <vector>

static pthread_mutex_t g_input_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_pasteboard_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t g_held_buttons_mask = 0u;
static std::set<uint16_t> g_held_keys;
static int64_t g_last_clip_change_count = -1;
static double g_cursor_x = 0.0;
static double g_cursor_y = 0.0;
static bool g_cursor_valid = false;
static uint64_t g_last_cursor_move_us = 0u;

static uint32_t button_to_mask(uint8_t button) {
    switch (button) {
        case MD_BTN_LEFT:   return (1u << 0);
        case MD_BTN_RIGHT:  return (1u << 1);
        case MD_BTN_MIDDLE: return (1u << 2);
        default:            return 0u;
    }
}

static CGEventFlags modifiers_to_cg_flags(uint8_t mods) {
    CGEventFlags flags = 0;
    if ((mods & MD_MOD_SHIFT) != 0u) flags |= kCGEventFlagMaskShift;
    if ((mods & MD_MOD_CTRL) != 0u) flags |= kCGEventFlagMaskControl;
    if ((mods & MD_MOD_OPT) != 0u) flags |= kCGEventFlagMaskAlternate;
    if ((mods & MD_MOD_CMD) != 0u) flags |= kCGEventFlagMaskCommand;
    if ((mods & MD_MOD_FN) != 0u) flags |= kCGEventFlagMaskSecondaryFn;
    return flags;
}

static CGPoint current_cursor_location(void) {
    CGPoint cur = CGPointZero;
    CGEventRef probe = CGEventCreate(NULL);
    if (probe) {
        cur = CGEventGetLocation(probe);
        CFRelease(probe);
    }
    return cur;
}

static bool lookup_window_bounds(uint32_t window_id, CGRect *out_rect) {
    if (window_id == 0u || !out_rect) {
        return false;
    }
    CFArrayRef arr = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow,
                                                (CGWindowID)window_id);
    if (!arr) {
        return false;
    }
    bool found = false;
    if (CFArrayGetCount(arr) > 0) {
        CFDictionaryRef dict = (CFDictionaryRef)CFArrayGetValueAtIndex(arr, 0);
        if (dict) {
            CFDictionaryRef bounds_dict = (CFDictionaryRef)CFDictionaryGetValue(dict, kCGWindowBounds);
            if (bounds_dict && CGRectMakeWithDictionaryRepresentation(bounds_dict, out_rect)) {
                if (out_rect->size.width > 1.0 && out_rect->size.height > 1.0) {
                    found = true;
                }
            }
        }
    }
    CFRelease(arr);
    return found;
}

static CGRect virtual_desktop_bounds(void) {
    CGDirectDisplayID displays[16];
    uint32_t count = 0u;
    if (CGGetActiveDisplayList(16u, displays, &count) != kCGErrorSuccess || count == 0u) {
        return CGDisplayBounds(CGMainDisplayID());
    }
    CGRect total = CGDisplayBounds(displays[0]);
    for (uint32_t i = 1u; i < count; ++i) {
        total = CGRectUnion(total, CGDisplayBounds(displays[i]));
    }
    return total;
}

static CGPoint resolve_target_point(const MdMouseEvent *ev,
                                    uint32_t focus_window_id,
                                    bool cropped,
                                    bool commit_cache) {
    uint64_t now_us = md_now_us();

    if (ev->action == MD_MOUSE_DOWN_AT_CURSOR || ev->action == MD_MOUSE_UP_AT_CURSOR) {
        if (commit_cache && g_cursor_valid && now_us <= g_last_cursor_move_us + 250000u) {
            return CGPointMake(g_cursor_x, g_cursor_y);
        }
        CGPoint cur = current_cursor_location();
        if (commit_cache) {
            g_cursor_x = cur.x;
            g_cursor_y = cur.y;
            g_cursor_valid = true;
        }
        return cur;
    }

    if (ev->action == MD_MOUSE_MOVE_REL) {
        CGPoint actual = current_cursor_location();
        double cur_x = g_cursor_x;
        double cur_y = g_cursor_y;
        double drift_x = actual.x - cur_x;
        double drift_y = actual.y - cur_y;
        bool physical_moved = (drift_x * drift_x + drift_y * drift_y) > 25.0;
        if (!commit_cache || !g_cursor_valid || now_us > g_last_cursor_move_us + 180000u || physical_moved) {
            cur_x = actual.x;
            cur_y = actual.y;
        }
        cur_x += (double)ev->x / 16.0;
        cur_y += (double)ev->y / 16.0;
        CGRect bounds = virtual_desktop_bounds();
        double max_x = CGRectGetMaxX(bounds) - 1.0;
        double max_y = CGRectGetMaxY(bounds) - 1.0;
        cur_x = std::max((double)bounds.origin.x, std::min(cur_x, max_x));
        cur_y = std::max((double)bounds.origin.y, std::min(cur_y, max_y));
        if (commit_cache) {
            g_cursor_x = cur_x;
            g_cursor_y = cur_y;
            g_cursor_valid = true;
            g_last_cursor_move_us = now_us;
        }
        return CGPointMake(cur_x, cur_y);
    }

    CGRect target_rect = CGDisplayBounds(CGMainDisplayID());
    if (cropped && focus_window_id != 0u) {
        CGRect win_rect = CGRectZero;
        if (lookup_window_bounds(focus_window_id, &win_rect)) {
            target_rect = win_rect;
        }
    }

    double nx = (double)std::max((int32_t)0, std::min(ev->x, (int32_t)65535)) / 65535.0;
    double ny = (double)std::max((int32_t)0, std::min(ev->y, (int32_t)65535)) / 65535.0;
    CGPoint pt;
    pt.x = target_rect.origin.x + nx * std::max(1.0, target_rect.size.width - 1.0);
    pt.y = target_rect.origin.y + ny * std::max(1.0, target_rect.size.height - 1.0);
    if (commit_cache) {
        g_cursor_x = pt.x;
        g_cursor_y = pt.y;
        g_cursor_valid = true;
        g_last_cursor_move_us = now_us;
    }
    return pt;
}

MdStatus md_macos_inject_mouse(const MdMouseEvent *ev,
                               uint32_t focus_window_id,
                               bool cropped) {
    if (!ev) {
        return MD_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&g_input_lock);

    CGPoint pt = resolve_target_point(ev, focus_window_id, cropped, true);
    CGEventType ev_type = kCGEventMouseMoved;
    CGMouseButton cg_btn = kCGMouseButtonLeft;

    bool is_down = (ev->action == MD_MOUSE_DOWN || ev->action == MD_MOUSE_DOWN_AT_CURSOR);
    bool is_up = (ev->action == MD_MOUSE_UP || ev->action == MD_MOUSE_UP_AT_CURSOR);

    if (is_down) {
        uint8_t btn = (ev->button != MD_BTN_NONE) ? ev->button : MD_BTN_LEFT;
        g_held_buttons_mask |= button_to_mask(btn);
        if (btn == MD_BTN_RIGHT) {
            ev_type = kCGEventRightMouseDown;
            cg_btn = kCGMouseButtonRight;
        } else if (btn == MD_BTN_MIDDLE) {
            ev_type = kCGEventOtherMouseDown;
            cg_btn = kCGMouseButtonCenter;
        } else {
            ev_type = kCGEventLeftMouseDown;
            cg_btn = kCGMouseButtonLeft;
        }
    } else if (is_up) {
        uint8_t btn = ev->button;
        if (btn == MD_BTN_NONE) {
            if ((g_held_buttons_mask & button_to_mask(MD_BTN_LEFT)) != 0u) btn = MD_BTN_LEFT;
            else if ((g_held_buttons_mask & button_to_mask(MD_BTN_RIGHT)) != 0u) btn = MD_BTN_RIGHT;
            else if ((g_held_buttons_mask & button_to_mask(MD_BTN_MIDDLE)) != 0u) btn = MD_BTN_MIDDLE;
            else btn = MD_BTN_LEFT;
        }
        g_held_buttons_mask &= ~button_to_mask(btn);
        if (btn == MD_BTN_RIGHT) {
            ev_type = kCGEventRightMouseUp;
            cg_btn = kCGMouseButtonRight;
        } else if (btn == MD_BTN_MIDDLE) {
            ev_type = kCGEventOtherMouseUp;
            cg_btn = kCGMouseButtonCenter;
        } else {
            ev_type = kCGEventLeftMouseUp;
            cg_btn = kCGMouseButtonLeft;
        }
    } else {
        if ((g_held_buttons_mask & button_to_mask(MD_BTN_LEFT)) != 0u) {
            ev_type = kCGEventLeftMouseDragged;
            cg_btn = kCGMouseButtonLeft;
        } else if ((g_held_buttons_mask & button_to_mask(MD_BTN_RIGHT)) != 0u) {
            ev_type = kCGEventRightMouseDragged;
            cg_btn = kCGMouseButtonRight;
        } else if ((g_held_buttons_mask & button_to_mask(MD_BTN_MIDDLE)) != 0u) {
            ev_type = kCGEventOtherMouseDragged;
            cg_btn = kCGMouseButtonCenter;
        } else {
            ev_type = kCGEventMouseMoved;
            cg_btn = kCGMouseButtonLeft;
        }
    }

    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    if (src) {
        CGEventSourceSetLocalEventsSuppressionInterval(src, 0.0);
    }
    CGEventRef cg_ev = CGEventCreateMouseEvent(src, ev_type, pt, cg_btn);
    if (src) CFRelease(src);
    if (!cg_ev) {
        pthread_mutex_unlock(&g_input_lock);
        return MD_ERR_IO;
    }

    if (ev->action == MD_MOUSE_MOVE_REL) {
        int64_t dx_i = (int64_t)((ev->x >= 0) ? ((ev->x + 8) / 16) : ((ev->x - 8) / 16));
        int64_t dy_i = (int64_t)((ev->y >= 0) ? ((ev->y + 8) / 16) : ((ev->y - 8) / 16));
        CGEventSetIntegerValueField(cg_ev, kCGMouseEventDeltaX, dx_i);
        CGEventSetIntegerValueField(cg_ev, kCGMouseEventDeltaY, dy_i);
    }
    if (is_down || is_up) {
        int64_t clicks = (ev->click_count > 0u) ? (int64_t)ev->click_count : 1;
        CGEventSetIntegerValueField(cg_ev, kCGMouseEventClickState, clicks);
    }
    if (ev->modifiers != 0u) {
        CGEventSetFlags(cg_ev, modifiers_to_cg_flags(ev->modifiers));
    }

    if (!is_down && !is_up && g_held_buttons_mask == 0u) {
        (void)CGAssociateMouseAndMouseCursorPosition(true);
        (void)CGWarpMouseCursorPosition(pt);
    }

    CGEventPost(kCGHIDEventTap, cg_ev);
    CFRelease(cg_ev);

    pthread_mutex_unlock(&g_input_lock);
    return MD_OK;
}

bool md_macos_get_cursor_norm_ex(uint32_t focus_window_id,
                                 bool cropped,
                                 uint16_t *out_nx,
                                 uint16_t *out_ny,
                                 uint16_t *out_disp_w,
                                 uint16_t *out_disp_h) {
    if (!out_nx || !out_ny) {
        return false;
    }
    CGRect target_rect = CGDisplayBounds(CGMainDisplayID());
    if (cropped && focus_window_id != 0u) {
        CGRect win_rect = CGRectZero;
        if (lookup_window_bounds(focus_window_id, &win_rect)) {
            target_rect = win_rect;
        }
    }
    if (target_rect.size.width <= 1.0 || target_rect.size.height <= 1.0) {
        return false;
    }

    pthread_mutex_lock(&g_input_lock);
    uint64_t now_us = md_now_us();
    CGPoint pt;
    if (g_cursor_valid && now_us <= g_last_cursor_move_us + 250000u) {
        pt = CGPointMake(g_cursor_x, g_cursor_y);
    } else {
        pt = current_cursor_location();
    }
    pthread_mutex_unlock(&g_input_lock);

    double nx = (pt.x - target_rect.origin.x) / std::max(1.0, target_rect.size.width - 1.0);
    double ny = (pt.y - target_rect.origin.y) / std::max(1.0, target_rect.size.height - 1.0);
    nx = std::max(0.0, std::min(nx, 1.0));
    ny = std::max(0.0, std::min(ny, 1.0));
    *out_nx = (uint16_t)(nx * 65535.0 + 0.5);
    *out_ny = (uint16_t)(ny * 65535.0 + 0.5);
    if (out_disp_w) {
        double w = std::max(1.0, std::min(target_rect.size.width, 65535.0));
        *out_disp_w = (uint16_t)(w + 0.5);
    }
    if (out_disp_h) {
        double h = std::max(1.0, std::min(target_rect.size.height, 65535.0));
        *out_disp_h = (uint16_t)(h + 0.5);
    }
    return true;
}

bool md_macos_get_cursor_norm(uint32_t focus_window_id,
                              bool cropped,
                              uint16_t *out_nx,
                              uint16_t *out_ny) {
    return md_macos_get_cursor_norm_ex(focus_window_id, cropped, out_nx, out_ny, NULL, NULL);
}

MdStatus md_macos_inject_scroll(const MdScrollEvent *ev) {
    if (!ev) {
        return MD_ERR_INVALID_ARG;
    }

    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    CGEventRef cg_ev = CGEventCreateScrollWheelEvent2(src,
                                                      kCGScrollEventUnitPixel,
                                                      2,
                                                      ev->dy_px,
                                                      ev->dx_px,
                                                      0);
    if (src) CFRelease(src);
    if (!cg_ev) {
        return MD_ERR_IO;
    }

    if (ev->modifiers != 0u) {
        CGEventSetFlags(cg_ev, modifiers_to_cg_flags(ev->modifiers));
    }
    if (ev->phase == 1u) CGEventSetIntegerValueField(cg_ev, kCGScrollWheelEventScrollPhase, 1);
    else if (ev->phase == 2u) CGEventSetIntegerValueField(cg_ev, kCGScrollWheelEventScrollPhase, 2);
    else if (ev->phase == 3u) CGEventSetIntegerValueField(cg_ev, kCGScrollWheelEventScrollPhase, 4);

    CGEventPost(kCGHIDEventTap, cg_ev);
    CFRelease(cg_ev);
    return MD_OK;
}

static MdStatus post_key_combo(CGKeyCode keycode, CGEventFlags flags) {
    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    CGEventRef down = CGEventCreateKeyboardEvent(src, keycode, true);
    CGEventRef up = CGEventCreateKeyboardEvent(src, keycode, false);
    if (src) CFRelease(src);
    if (!down || !up) {
        if (down) CFRelease(down);
        if (up) CFRelease(up);
        return MD_ERR_IO;
    }

    CGEventSetFlags(down, flags);
    CGEventSetFlags(up, flags);
    CGEventPost(kCGHIDEventTap, down);
    CGEventPost(kCGHIDEventTap, up);
    CFRelease(down);
    CFRelease(up);
    return MD_OK;
}

MdStatus md_macos_inject_key(const MdKeyEvent *ev) {
    if (!ev) {
        return MD_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&g_input_lock);
    if (ev->is_down != 0u) g_held_keys.insert(ev->mac_keycode);
    else g_held_keys.erase(ev->mac_keycode);

    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    CGEventRef cg_ev = CGEventCreateKeyboardEvent(src, (CGKeyCode)ev->mac_keycode, ev->is_down != 0u);
    if (src) CFRelease(src);
    if (!cg_ev) {
        pthread_mutex_unlock(&g_input_lock);
        return MD_ERR_IO;
    }
    CGEventSetFlags(cg_ev, modifiers_to_cg_flags(ev->modifiers));
    CGEventPost(kCGHIDEventTap, cg_ev);
    CFRelease(cg_ev);
    pthread_mutex_unlock(&g_input_lock);
    return MD_OK;
}

void md_macos_release_held_inputs(void) {
    pthread_mutex_lock(&g_input_lock);
    if (g_held_buttons_mask == 0u && g_held_keys.empty()) {
        pthread_mutex_unlock(&g_input_lock);
        return;
    }

    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    if (g_held_buttons_mask != 0u) {
        CGPoint cur = current_cursor_location();
        struct BtnSpec {
            uint32_t mask;
            CGEventType up_type;
            CGMouseButton btn;
        };
        static const BtnSpec kSpecs[3] = {
            {1u << 0, kCGEventLeftMouseUp, kCGMouseButtonLeft},
            {1u << 1, kCGEventRightMouseUp, kCGMouseButtonRight},
            {1u << 2, kCGEventOtherMouseUp, kCGMouseButtonCenter}
        };
        for (size_t i = 0u; i < 3u; ++i) {
            if ((g_held_buttons_mask & kSpecs[i].mask) != 0u) {
                CGEventRef up = CGEventCreateMouseEvent(src, kSpecs[i].up_type, cur, kSpecs[i].btn);
                if (up) {
                    CGEventSetIntegerValueField(up, kCGMouseEventClickState, 1);
                    CGEventPost(kCGHIDEventTap, up);
                    CFRelease(up);
                }
            }
        }
        g_held_buttons_mask = 0u;
    }

    for (uint16_t kc : g_held_keys) {
        CGEventRef up = CGEventCreateKeyboardEvent(src, (CGKeyCode)kc, false);
        if (up) {
            CGEventSetFlags(up, 0);
            CGEventPost(kCGHIDEventTap, up);
            CFRelease(up);
        }
    }
    g_held_keys.clear();
    g_cursor_valid = false;

    if (src) CFRelease(src);
    pthread_mutex_unlock(&g_input_lock);
}

MdStatus md_macos_inject_text(const char *utf8_text, size_t len) {
    if (!utf8_text || len == 0u) {
        return MD_ERR_INVALID_ARG;
    }
    @autoreleasepool {
        NSString *str = [[NSString alloc] initWithBytes:utf8_text
                                                 length:len
                                               encoding:NSUTF8StringEncoding];
        if (!str || str.length == 0u) {
            return MD_ERR_INVALID_ARG;
        }

        NSUInteger total_u16 = str.length;
        std::vector<UniChar> chars(total_u16);
        [str getCharacters:chars.data() range:NSMakeRange(0, total_u16)];

        CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
        const NSUInteger kMaxChunk = 20u;
        NSUInteger idx = 0u;
        while (idx < total_u16) {
            NSUInteger chunk = std::min(kMaxChunk, total_u16 - idx);
            if (chunk > 1u && idx + chunk < total_u16) {
                UniChar last_ch = chars[idx + chunk - 1u];
                if (last_ch >= 0xD800u && last_ch <= 0xDBFFu) {
                    chunk -= 1u;
                }
            }

            CGEventRef down = CGEventCreateKeyboardEvent(src, 0, true);
            CGEventRef up = CGEventCreateKeyboardEvent(src, 0, false);
            if (down && up) {
                CGEventKeyboardSetUnicodeString(down, (UniCharCount)chunk, &chars[idx]);
                CGEventKeyboardSetUnicodeString(up, (UniCharCount)chunk, &chars[idx]);
                CGEventPost(kCGHIDEventTap, down);
                CGEventPost(kCGHIDEventTap, up);
            }
            if (down) CFRelease(down);
            if (up) CFRelease(up);
            idx += chunk;
        }
        if (src) CFRelease(src);
    }
    return MD_OK;
}

MdStatus md_macos_inject_macro(MdMacroKind kind) {
    switch (kind) {
        case MD_MACRO_APPROVE_ENTER:
        case MD_MACRO_ENTER:           return post_key_combo((CGKeyCode)kVK_Return, 0);
        case MD_MACRO_INTERRUPT_ESC:   return post_key_combo((CGKeyCode)kVK_Escape, 0);
        case MD_MACRO_STOP_CTRL_C:     return post_key_combo((CGKeyCode)kVK_ANSI_C, kCGEventFlagMaskControl);
        case MD_MACRO_SPACE_LEFT:      return post_key_combo((CGKeyCode)kVK_LeftArrow, kCGEventFlagMaskControl);
        case MD_MACRO_SPACE_RIGHT:     return post_key_combo((CGKeyCode)kVK_RightArrow, kCGEventFlagMaskControl);
        case MD_MACRO_MISSION_CONTROL: return post_key_combo((CGKeyCode)kVK_UpArrow, kCGEventFlagMaskControl);
        case MD_MACRO_APP_SWITCH:      return post_key_combo((CGKeyCode)kVK_Tab, kCGEventFlagMaskCommand);
        case MD_MACRO_SPOTLIGHT:       return post_key_combo((CGKeyCode)kVK_Space, kCGEventFlagMaskCommand);
        case MD_MACRO_COPY:            return post_key_combo((CGKeyCode)kVK_ANSI_C, kCGEventFlagMaskCommand);
        case MD_MACRO_PASTE:           return post_key_combo((CGKeyCode)kVK_ANSI_V, kCGEventFlagMaskCommand);
        case MD_MACRO_UNDO:            return post_key_combo((CGKeyCode)kVK_ANSI_Z, kCGEventFlagMaskCommand);
        case MD_MACRO_CMD_K:           return post_key_combo((CGKeyCode)kVK_ANSI_K, kCGEventFlagMaskCommand);
        case MD_MACRO_ZOOM_CARET:      return post_key_combo((CGKeyCode)kVK_ANSI_Equal, kCGEventFlagMaskCommand);
        default:                       return MD_ERR_UNSUPPORTED;
    }
}

MdStatus md_macos_set_clipboard_text(const char *utf8_text, size_t len) {
    if (!utf8_text) {
        return MD_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&g_pasteboard_lock);
    MdStatus st = MD_OK;
    @autoreleasepool {
        NSString *str = [[NSString alloc] initWithBytes:utf8_text
                                                 length:len
                                               encoding:NSUTF8StringEncoding];
        if (!str) {
            st = MD_ERR_INVALID_ARG;
        } else {
            NSPasteboard *pb = [NSPasteboard generalPasteboard];
            [pb clearContents];
            if (![pb setString:str forType:NSPasteboardTypeString]) {
                st = MD_ERR_IO;
            }
            g_last_clip_change_count = (int64_t)[pb changeCount];
        }
    }
    pthread_mutex_unlock(&g_pasteboard_lock);
    return st;
}

MdStatus md_macos_paste_text_preserve_clipboard(const char *utf8_text, size_t len) {
    if (!utf8_text || len == 0u) {
        return MD_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&g_pasteboard_lock);
    MdStatus st = MD_OK;
    @autoreleasepool {
        NSString *str = [[NSString alloc] initWithBytes:utf8_text
                                                 length:len
                                               encoding:NSUTF8StringEncoding];
        if (!str) {
            st = MD_ERR_INVALID_ARG;
        } else {
            NSPasteboard *pb = [NSPasteboard generalPasteboard];
            NSString *prev_str = [pb stringForType:NSPasteboardTypeString];
            NSData *prev_png = [pb dataForType:NSPasteboardTypePNG];

            [pb clearContents];
            [pb setString:str forType:NSPasteboardTypeString];
            [pb setData:[NSData data] forType:@"org.nspasteboard.TransientType"];
            [pb setData:[NSData data] forType:@"org.nspasteboard.AutoGeneratedType"];
            g_last_clip_change_count = (int64_t)[pb changeCount];

            st = post_key_combo((CGKeyCode)kVK_ANSI_V, kCGEventFlagMaskCommand);

            struct timespec ts = {0, 80000000L}; /* 80 ms for target app to read pasteboard */
            nanosleep(&ts, NULL);

            [pb clearContents];
            if (prev_png != nil) {
                [pb setData:prev_png forType:NSPasteboardTypePNG];
            }
            if (prev_str != nil) {
                [pb setString:prev_str forType:NSPasteboardTypeString];
            }
            g_last_clip_change_count = (int64_t)[pb changeCount];
        }
    }
    pthread_mutex_unlock(&g_pasteboard_lock);
    return st;
}

static MdStatus read_pasteboard_text_locked(NSPasteboard *pb,
                                            char *out_buf,
                                            size_t cap,
                                            size_t *out_len) {
    *out_len = 0u;
    out_buf[0] = '\0';
    NSString *str = [pb stringForType:NSPasteboardTypeString];
    if (str == nil) return MD_OK;
    NSData *data = [str dataUsingEncoding:NSUTF8StringEncoding];
    if (data == nil) return MD_OK;
    size_t copy_len = std::min((size_t)data.length, cap - 1u);
    if (copy_len > 0u) std::memcpy(out_buf, data.bytes, copy_len);
    out_buf[copy_len] = '\0';
    *out_len = copy_len;
    return (data.length >= cap) ? MD_ERR_BUFFER_TOO_SMALL : MD_OK;
}

MdStatus md_macos_get_clipboard_text(char *out_buf, size_t cap, size_t *out_len) {
    if (!out_buf || cap == 0u || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&g_pasteboard_lock);
    MdStatus st = MD_OK;
    @autoreleasepool {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        st = read_pasteboard_text_locked(pb, out_buf, cap, out_len);
    }
    pthread_mutex_unlock(&g_pasteboard_lock);
    return st;
}

bool md_macos_clipboard_poll_if_changed(char *out_buf, size_t cap, size_t *out_len) {
    if (!out_buf || cap == 0u || !out_len) {
        return false;
    }
    *out_len = 0u;
    out_buf[0] = '\0';

    int64_t gen = 0;
    char *heap_utf8 = NULL;
    size_t len = 0u;
    MdStatus st = md_macos_clipboard_peek_if_changed(cap - 1u, &gen, &heap_utf8, &len);
    if (st != MD_OK || !heap_utf8 || len == 0u) {
        std::free(heap_utf8);
        return false;
    }
    std::memcpy(out_buf, heap_utf8, len + 1u);
    std::free(heap_utf8);
    *out_len = len;
    md_macos_clipboard_ack_gen(gen);
    return true;
}

MdStatus md_macos_clipboard_peek_if_changed(size_t max_bytes,
                                            int64_t *out_gen,
                                            char **out_utf8,
                                            size_t *out_len) {
    if (!out_gen || !out_utf8 || !out_len || max_bytes == 0u) {
        return MD_ERR_INVALID_ARG;
    }
    *out_gen = 0;
    *out_utf8 = NULL;
    *out_len = 0u;

    pthread_mutex_lock(&g_pasteboard_lock);
    MdStatus st = MD_OK;
    @autoreleasepool {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        int64_t cur = (int64_t)[pb changeCount];
        if (g_last_clip_change_count < 0) {
            g_last_clip_change_count = cur;
        } else if (cur != g_last_clip_change_count) {
            NSArray<NSPasteboardType> *types = [pb types];
            BOOL skip_transient = NO;
            if (types != nil) {
                for (NSPasteboardType t in types) {
                    if ([t isEqualToString:@"org.nspasteboard.TransientType"] ||
                        [t isEqualToString:@"org.nspasteboard.AutoGeneratedType"] ||
                        [t isEqualToString:@"org.nspasteboard.ConcealedType"] ||
                        [t isEqualToString:@"com.agilebits.onepassword"]) {
                        skip_transient = YES;
                        break;
                    }
                }
            }
            if (skip_transient) {
                g_last_clip_change_count = cur;
            } else {
                NSString *str = [pb stringForType:NSPasteboardTypeString];
                if (str == nil) {
                    g_last_clip_change_count = cur;
                } else {
                    NSData *data = [str dataUsingEncoding:NSUTF8StringEncoding];
                    if (data == nil || data.length == 0u) {
                        g_last_clip_change_count = cur;
                    } else if (data.length > max_bytes) {
                        st = MD_ERR_BUFFER_TOO_SMALL;
                    } else {
                        size_t n = (size_t)data.length;
                        char *buf = (char *)std::malloc(n + 1u);
                        if (!buf) {
                            st = MD_ERR_NOMEM;
                        } else {
                            std::memcpy(buf, data.bytes, n);
                            buf[n] = '\0';
                            *out_gen = cur;
                            *out_utf8 = buf;
                            *out_len = n;
                        }
                    }
                }
            }
        }
    }
    pthread_mutex_unlock(&g_pasteboard_lock);
    return st;
}

void md_macos_clipboard_ack_gen(int64_t gen) {
    pthread_mutex_lock(&g_pasteboard_lock);
    if (g_last_clip_change_count < 0 || gen > g_last_clip_change_count) {
        g_last_clip_change_count = gen;
    }
    pthread_mutex_unlock(&g_pasteboard_lock);
}

static MdStatus write_image_to_pasteboard_locked(NSPasteboard *pb,
                                                 const uint8_t *img_bytes,
                                                 size_t len) {
    NSData *raw = [NSData dataWithBytes:img_bytes length:len];
    NSImage *img = [[NSImage alloc] initWithData:raw];
    [pb clearContents];

    bool is_png = (img_bytes[0] == 0x89u && img_bytes[1] == 0x50u &&
                   img_bytes[2] == 0x4Eu && img_bytes[3] == 0x47u);
    bool wrote = false;
    if (is_png) {
        wrote = [pb setData:raw forType:NSPasteboardTypePNG] ? true : false;
    }
    if (img != nil) {
        NSData *tiff = [img TIFFRepresentation];
        if (tiff != nil) {
            if (!wrote) {
                NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:tiff];
                NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
                if (png != nil && [pb setData:png forType:NSPasteboardTypePNG]) {
                    wrote = true;
                }
            }
            if ([pb setData:tiff forType:NSPasteboardTypeTIFF]) {
                wrote = true;
            }
        }
    }
    return wrote ? MD_OK : MD_ERR_INVALID_ARG;
}

MdStatus md_macos_set_clipboard_image(const uint8_t *img_bytes, size_t len) {
    if (!img_bytes || len < 8u) {
        return MD_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&g_pasteboard_lock);
    MdStatus st = MD_OK;
    @autoreleasepool {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        st = write_image_to_pasteboard_locked(pb, img_bytes, len);
        g_last_clip_change_count = (int64_t)[pb changeCount];
    }
    pthread_mutex_unlock(&g_pasteboard_lock);
    return st;
}

MdStatus md_macos_set_clipboard_image_and_paste(const uint8_t *img_bytes, size_t len) {
    MdStatus st = md_macos_set_clipboard_image(img_bytes, len);
    if (st != MD_OK) {
        return st;
    }
    return post_key_combo((CGKeyCode)kVK_ANSI_V, kCGEventFlagMaskCommand);
}

/* Unified dormant-safe host clipboard API (types.h) */
RelayStatus host_clipboard_set_text(const char *utf8, size_t len, bool paste) {
    if (!utf8) {
        return STATUS_ERR_INVALID;
    }
    MdStatus st = md_macos_set_clipboard_text(utf8, len);
    if (st != MD_OK) {
        return STATUS_ERR_IO;
    }
    if (paste) {
        (void)post_key_combo((CGKeyCode)kVK_ANSI_V, kCGEventFlagMaskCommand);
    }
    return STATUS_OK;
}

RelayStatus host_clipboard_set_image(const uint8_t *bytes, size_t len, bool paste) {
    if (!bytes || len < 8u || len > MAX_CLIPBOARD_IMAGE_BYTES) {
        return STATUS_ERR_INVALID;
    }
    MdStatus st = paste ? md_macos_set_clipboard_image_and_paste(bytes, len)
                        : md_macos_set_clipboard_image(bytes, len);
    return (st == MD_OK) ? STATUS_OK : STATUS_ERR_IO;
}

RelayStatus host_paste_text_preserve_clipboard(const char *utf8, size_t len) {
    MdStatus st = md_macos_paste_text_preserve_clipboard(utf8, len);
    return (st == MD_OK) ? STATUS_OK : STATUS_ERR_IO;
}

MdStatus md_macos_validate_named_clipboard_roundtrip(void) {
    MdStatus st = MD_ERR_IO;
    @autoreleasepool {
        NSPasteboard *pb = [NSPasteboard pasteboardWithUniqueName];
        if (pb != nil) {
            const char *sentinel = "fastcontrol-isolated-pasteboard-v1";
            NSString *str = [NSString stringWithUTF8String:sentinel];
            [pb clearContents];
            BOOL text_ok = [pb setString:str forType:NSPasteboardTypeString];
            char readback[128];
            size_t rb_len = 0u;
            bool text_match = text_ok &&
                              read_pasteboard_text_locked(pb, readback, sizeof(readback), &rb_len) == MD_OK &&
                              std::strcmp(readback, sentinel) == 0;

            static const uint8_t kTinyPng[] = {
                0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
                0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
                0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
                0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4,
                0x89, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x44, 0x41,
                0x54, 0x78, 0x9C, 0x63, 0xF8, 0xCF, 0xC0, 0xF0,
                0x1F, 0x00, 0x05, 0x00, 0x01, 0xFF, 0x89, 0x99,
                0x3D, 0x1D, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
                0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82
            };
            bool img_ok = (write_image_to_pasteboard_locked(pb, kTinyPng, sizeof(kTinyPng)) == MD_OK) &&
                          ([pb dataForType:NSPasteboardTypePNG] != nil);

            [pb releaseGlobally];
            if (text_match && img_ok) {
                st = MD_OK;
            }
        }
    }
    return st;
}

MdStatus md_macos_validate_input_events(void) {
    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    CGPoint pt = CGPointMake(120.0, 120.0);
    CGEventRef m = CGEventCreateMouseEvent(src, kCGEventMouseMoved, pt, kCGMouseButtonLeft);
    CGEventRef s = CGEventCreateScrollWheelEvent2(src, kCGScrollEventUnitPixel, 2, -24, 0, 0);
    CGEventRef k = CGEventCreateKeyboardEvent(src, (CGKeyCode)kVK_Return, true);

    MdMouseEvent direct_origin;
    std::memset(&direct_origin, 0, sizeof(direct_origin));
    direct_origin.action = MD_MOUSE_DOWN;
    direct_origin.button = MD_BTN_LEFT;
    direct_origin.x = 0;
    direct_origin.y = 0;
    CGPoint origin_pt = resolve_target_point(&direct_origin, 0u, false, false);
    CGRect main_bounds = CGDisplayBounds(CGMainDisplayID());
    bool origin_ok = (std::abs(origin_pt.x - main_bounds.origin.x) < 1.0 &&
                      std::abs(origin_pt.y - main_bounds.origin.y) < 1.0);

    MdMouseEvent at_cursor;
    std::memset(&at_cursor, 0, sizeof(at_cursor));
    at_cursor.action = MD_MOUSE_DOWN_AT_CURSOR;
    at_cursor.button = MD_BTN_LEFT;
    at_cursor.x = 0;
    at_cursor.y = 0;
    CGPoint live_cur = current_cursor_location();
    CGPoint resolved_cur = resolve_target_point(&at_cursor, 0u, false, false);
    bool cursor_ok = (std::abs(resolved_cur.x - live_cur.x) <= 2.0 &&
                      std::abs(resolved_cur.y - live_cur.y) <= 2.0);

    bool ok = (m != NULL && s != NULL && k != NULL && origin_ok && cursor_ok);
    if (k) {
        UniChar sample[4] = {'T', 'e', 's', 't'};
        CGEventKeyboardSetUnicodeString(k, 4, sample);
        CGEventSetFlags(k, modifiers_to_cg_flags(MD_MOD_CMD | MD_MOD_SHIFT));
        if ((CGEventGetFlags(k) & kCGEventFlagMaskCommand) == 0) {
            ok = false;
        }
    }
    if (m) CFRelease(m);
    if (s) CFRelease(s);
    if (k) CFRelease(k);
    if (src) CFRelease(src);

    md_macos_release_held_inputs();
    return ok ? MD_OK : MD_ERR_IO;
}
