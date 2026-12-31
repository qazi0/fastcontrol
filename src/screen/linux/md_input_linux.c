/*
 * fastcontrol: Linux Input Translation, Cursor Position and Clipboard
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#include "md_linux_internal.h"

#include "types.h"

#include <linux/input-event-codes.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define NORM_MAX        65535.0
#define REL_UNITS_PER_PX 16.0
/* The compositor reports an injected move a frame or two late; until then our own position is
 * the newer one. */
#define CURSOR_SETTLE_US 250000u
#define WAKE_INTERVAL_US 5000000u

#define KEYSYM_BACKSPACE 0xFF08u
#define KEYSYM_TAB       0xFF09u
#define KEYSYM_RETURN    0xFF0Du
#define KEYSYM_UNICODE   0x01000000u

/* Every key this file can press is below this. */
#define HELD_KEYS 256u

static pthread_mutex_t g_input_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    bool keys[HELD_KEYS];
    bool buttons[MD_BTN_MIDDLE + 1];
    double x; /* last position commanded or adopted, in stream pixels */
    double y;
    bool valid;
    uint64_t moved_us;
    int32_t seen_x; /* last position the compositor reported */
    int32_t seen_y;
    bool seen;
    uint16_t width;
    uint16_t height;
    uint64_t woke_us;
} g_in;

/* =========================================================================
 * Keyboard translation
 * ========================================================================= */

uint32_t md_linux_evdev_from_mac_keycode(uint16_t mac_keycode) {
    /* Indexed by kVK_* code: both sides name physical positions, so this holds for any layout. */
    static const uint8_t map[128] = {
        [0x00] = KEY_A, [0x01] = KEY_S, [0x02] = KEY_D, [0x03] = KEY_F, [0x04] = KEY_H,
        [0x05] = KEY_G, [0x06] = KEY_Z, [0x07] = KEY_X, [0x08] = KEY_C, [0x09] = KEY_V,
        [0x0A] = KEY_102ND, [0x0B] = KEY_B, [0x0C] = KEY_Q, [0x0D] = KEY_W, [0x0E] = KEY_E,
        [0x0F] = KEY_R, [0x10] = KEY_Y, [0x11] = KEY_T, [0x12] = KEY_1, [0x13] = KEY_2,
        [0x14] = KEY_3, [0x15] = KEY_4, [0x16] = KEY_6, [0x17] = KEY_5, [0x18] = KEY_EQUAL,
        [0x19] = KEY_9, [0x1A] = KEY_7, [0x1B] = KEY_MINUS, [0x1C] = KEY_8, [0x1D] = KEY_0,
        [0x1E] = KEY_RIGHTBRACE, [0x1F] = KEY_O, [0x20] = KEY_U, [0x21] = KEY_LEFTBRACE,
        [0x22] = KEY_I, [0x23] = KEY_P, [0x24] = KEY_ENTER, [0x25] = KEY_L, [0x26] = KEY_J,
        [0x27] = KEY_APOSTROPHE, [0x28] = KEY_K, [0x29] = KEY_SEMICOLON, [0x2A] = KEY_BACKSLASH,
        [0x2B] = KEY_COMMA, [0x2C] = KEY_SLASH, [0x2D] = KEY_N, [0x2E] = KEY_M, [0x2F] = KEY_DOT,
        [0x30] = KEY_TAB, [0x31] = KEY_SPACE, [0x32] = KEY_GRAVE, [0x33] = KEY_BACKSPACE,
        [0x35] = KEY_ESC, [0x36] = KEY_RIGHTMETA, [0x37] = KEY_LEFTMETA, [0x38] = KEY_LEFTSHIFT,
        [0x39] = KEY_CAPSLOCK, [0x3A] = KEY_LEFTALT, [0x3B] = KEY_LEFTCTRL,
        [0x3C] = KEY_RIGHTSHIFT, [0x3D] = KEY_RIGHTALT, [0x3E] = KEY_RIGHTCTRL, [0x40] = KEY_F17,
        [0x41] = KEY_KPDOT, [0x43] = KEY_KPASTERISK, [0x45] = KEY_KPPLUS, [0x47] = KEY_NUMLOCK,
        [0x48] = KEY_VOLUMEUP, [0x49] = KEY_VOLUMEDOWN, [0x4A] = KEY_MUTE, [0x4B] = KEY_KPSLASH,
        [0x4C] = KEY_KPENTER, [0x4E] = KEY_KPMINUS, [0x4F] = KEY_F18, [0x50] = KEY_F19,
        [0x51] = KEY_KPEQUAL, [0x52] = KEY_KP0, [0x53] = KEY_KP1, [0x54] = KEY_KP2,
        [0x55] = KEY_KP3, [0x56] = KEY_KP4, [0x57] = KEY_KP5, [0x58] = KEY_KP6, [0x59] = KEY_KP7,
        [0x5A] = KEY_F20, [0x5B] = KEY_KP8, [0x5C] = KEY_KP9, [0x5D] = KEY_YEN, [0x5E] = KEY_RO,
        [0x5F] = KEY_KPJPCOMMA, [0x60] = KEY_F5, [0x61] = KEY_F6, [0x62] = KEY_F7, [0x63] = KEY_F3,
        [0x64] = KEY_F8, [0x65] = KEY_F9, [0x66] = KEY_MUHENKAN, [0x67] = KEY_F11,
        [0x68] = KEY_HENKAN, [0x69] = KEY_F13, [0x6A] = KEY_F16, [0x6B] = KEY_F14, [0x6D] = KEY_F10,
        [0x6E] = KEY_COMPOSE, [0x6F] = KEY_F12, [0x71] = KEY_F15, [0x72] = KEY_INSERT,
        [0x73] = KEY_HOME, [0x74] = KEY_PAGEUP, [0x75] = KEY_DELETE, [0x76] = KEY_F4,
        [0x77] = KEY_END, [0x78] = KEY_F2, [0x79] = KEY_PAGEDOWN, [0x7A] = KEY_F1,
        [0x7B] = KEY_LEFT, [0x7C] = KEY_RIGHT, [0x7D] = KEY_DOWN, [0x7E] = KEY_UP,
    };
    return mac_keycode < sizeof(map) ? map[mac_keycode] : 0u;
}

uint32_t md_linux_keysym_from_codepoint(uint32_t codepoint) {
    if (codepoint == '\n' || codepoint == '\r') return KEYSYM_RETURN;
    if (codepoint == '\t') return KEYSYM_TAB;
    if (codepoint == '\b' || codepoint == 0x7Fu) return KEYSYM_BACKSPACE;
    if (codepoint < 0x20u || (codepoint >= 0x80u && codepoint < 0xA0u)) return 0u;
    /* X11 keysyms equal the code point in Latin-1 and are offset from it above. */
    return codepoint <= 0xFFu ? codepoint : KEYSYM_UNICODE | codepoint;
}

static bool is_modifier(uint32_t key) {
    return key == KEY_LEFTSHIFT || key == KEY_RIGHTSHIFT || key == KEY_LEFTCTRL ||
           key == KEY_RIGHTCTRL || key == KEY_LEFTALT || key == KEY_RIGHTALT ||
           key == KEY_LEFTMETA || key == KEY_RIGHTMETA;
}

/* With g_input_lock held: press or release a key and remember it for release_held_inputs(). */
static MdStatus set_key(uint32_t key, bool down) {
    MdStatus st = md_linux_notify_keycode(key, down);
    if (st == MD_OK) g_in.keys[key] = down;
    return st;
}

/* With g_input_lock held: press the modifiers that are not down yet, tap key, let go of them. */
static MdStatus tap_chord(const uint32_t *mods, size_t mod_count, uint32_t key) {
    bool pressed[4] = {false};
    MdStatus st = MD_OK;
    for (size_t i = 0u; i < mod_count && st == MD_OK; ++i) {
        if (g_in.keys[mods[i]]) continue;
        st = set_key(mods[i], true);
        pressed[i] = st == MD_OK;
    }
    if (st == MD_OK) st = set_key(key, true);
    if (st == MD_OK) st = set_key(key, false);
    for (size_t i = mod_count; i > 0u; --i) {
        if (pressed[i - 1u]) (void)set_key(mods[i - 1u], false);
    }
    return st;
}

MdStatus md_linux_inject_key(const MdKeyEvent *ev) {
    if (ev == NULL) return MD_ERR_INVALID_ARG;
    uint32_t key = md_linux_evdev_from_mac_keycode(ev->mac_keycode);
    if (key == 0u) return MD_ERR_UNSUPPORTED;
    bool down = ev->is_down != 0u;

    (void)pthread_mutex_lock(&g_input_lock);
    MdStatus st = MD_OK;
    if (key == KEY_CAPSLOCK) {
        /* macOS sends "down" when the lock turns on and "up" when it turns off; here every
         * press toggles it. */
        st = tap_chord(NULL, 0u, key);
    } else if (!down) {
        st = set_key(key, false);
    } else if (!g_in.keys[key]) {
        /* A viewer's repeats are skipped above: the compositor repeats held keys itself. */
        uint32_t mods[4];
        size_t count = 0u;
        if (!is_modifier(key)) {
            /* On-screen keyboards send modifiers with the key instead of on their own. */
            bool shift = g_in.keys[KEY_LEFTSHIFT] || g_in.keys[KEY_RIGHTSHIFT];
            bool ctrl = g_in.keys[KEY_LEFTCTRL] || g_in.keys[KEY_RIGHTCTRL];
            bool alt = g_in.keys[KEY_LEFTALT] || g_in.keys[KEY_RIGHTALT];
            bool meta = g_in.keys[KEY_LEFTMETA] || g_in.keys[KEY_RIGHTMETA];
            if ((ev->modifiers & MD_MOD_SHIFT) != 0u && !shift) mods[count++] = KEY_LEFTSHIFT;
            if ((ev->modifiers & MD_MOD_CTRL) != 0u && !ctrl) mods[count++] = KEY_LEFTCTRL;
            if ((ev->modifiers & MD_MOD_OPT) != 0u && !alt) mods[count++] = KEY_LEFTALT;
            if ((ev->modifiers & MD_MOD_CMD) != 0u && !meta) mods[count++] = KEY_LEFTMETA;
        }
        st = count > 0u ? tap_chord(mods, count, key) : set_key(key, true);
    }
    (void)pthread_mutex_unlock(&g_input_lock);
    return st;
}

MdStatus md_linux_inject_macro(MdMacroKind kind) {
    uint32_t mods[2] = {KEY_LEFTCTRL, 0u};
    size_t count = 1u;
    uint32_t key = 0u;
    switch (kind) {
        case MD_MACRO_APPROVE_ENTER:
        case MD_MACRO_ENTER:         key = KEY_ENTER; count = 0u; break;
        case MD_MACRO_INTERRUPT_ESC: key = KEY_ESC; count = 0u; break;
        case MD_MACRO_STOP_CTRL_C:
        case MD_MACRO_COPY:          key = KEY_C; break;
        case MD_MACRO_PASTE:         key = KEY_V; break;
        case MD_MACRO_UNDO:          key = KEY_Z; break;
        case MD_MACRO_CMD_K:         key = KEY_K; break;
        case MD_MACRO_ZOOM_CARET:    key = KEY_EQUAL; break;
        case MD_MACRO_SPACE_LEFT:    key = KEY_PAGEUP; mods[0] = KEY_LEFTMETA; break;
        case MD_MACRO_SPACE_RIGHT:   key = KEY_PAGEDOWN; mods[0] = KEY_LEFTMETA; break;
        case MD_MACRO_APP_SWITCH:    key = KEY_TAB; mods[0] = KEY_LEFTALT; break;
        /* GNOME's overview is both the window overview and the search. */
        case MD_MACRO_MISSION_CONTROL:
        case MD_MACRO_SPOTLIGHT:     key = KEY_LEFTMETA; count = 0u; break;
        default:                     return MD_ERR_UNSUPPORTED;
    }
    (void)pthread_mutex_lock(&g_input_lock);
    MdStatus st = tap_chord(mods, count, key);
    (void)pthread_mutex_unlock(&g_input_lock);
    return st;
}

MdStatus md_linux_inject_text(const char *utf8_text, size_t len) {
    if (utf8_text == NULL || len == 0u) return MD_ERR_INVALID_ARG;

    /* Only characters on the keyboard layout can be typed. ASCII always is; the rest goes
     * through the clipboard, which this replaces. */
    for (size_t i = 0u; i < len; ++i) {
        if ((uint8_t)utf8_text[i] < 0x80u) continue;
        MdStatus st = md_linux_set_clipboard_text(utf8_text, len);
        return st == MD_OK ? md_linux_inject_macro(MD_MACRO_PASTE) : st;
    }
    MdStatus st = MD_OK;
    (void)pthread_mutex_lock(&g_input_lock);
    for (size_t i = 0u; i < len && st == MD_OK; ++i) {
        if (utf8_text[i] == '\n' && i > 0u && utf8_text[i - 1u] == '\r') continue;
        uint32_t keysym = md_linux_keysym_from_codepoint((uint8_t)utf8_text[i]);
        if (keysym == 0u) continue;
        st = md_linux_notify_keysym(keysym, true);
        if (st == MD_OK) st = md_linux_notify_keysym(keysym, false);
    }
    (void)pthread_mutex_unlock(&g_input_lock);
    return st;
}

/* =========================================================================
 * Pointer
 * ========================================================================= */

static uint32_t evdev_button(uint8_t button) {
    switch (button) {
        case MD_BTN_RIGHT:  return BTN_RIGHT;
        case MD_BTN_MIDDLE: return BTN_MIDDLE;
        default:            return BTN_LEFT;
    }
}

static double clamp(double v, double hi) {
    return v < 0.0 ? 0.0 : (v > hi ? hi : v);
}

/* With g_input_lock held: prefer the compositor's position once our last move has settled, so
 * a mouse at the machine is followed too. */
static bool current_pos(double *x, double *y) {
    if (g_in.seen && (!g_in.valid || md_now_us() > g_in.moved_us + CURSOR_SETTLE_US)) {
        *x = (double)g_in.seen_x;
        *y = (double)g_in.seen_y;
        return true;
    }
    *x = g_in.x;
    *y = g_in.y;
    return g_in.valid;
}

static MdStatus move_to(double x, double y) {
    double max_x = g_in.width > 1u ? (double)(g_in.width - 1u) : 1.0;
    double max_y = g_in.height > 1u ? (double)(g_in.height - 1u) : 1.0;
    g_in.x = clamp(x, max_x);
    g_in.y = clamp(y, max_y);
    g_in.valid = true;
    g_in.moved_us = md_now_us();
    return md_linux_notify_pointer(g_in.x / max_x, g_in.y / max_y);
}

MdStatus md_linux_inject_mouse(const MdMouseEvent *ev) {
    if (ev == NULL) return MD_ERR_INVALID_ARG;
    bool down = ev->action == MD_MOUSE_DOWN || ev->action == MD_MOUSE_DOWN_AT_CURSOR;
    bool up = ev->action == MD_MOUSE_UP || ev->action == MD_MOUSE_UP_AT_CURSOR;
    bool at_cursor = ev->action == MD_MOUSE_DOWN_AT_CURSOR || ev->action == MD_MOUSE_UP_AT_CURSOR;

    MdStatus st = MD_OK;
    (void)pthread_mutex_lock(&g_input_lock);
    if (g_in.width == 0u || g_in.height == 0u) {
        st = MD_ERR_IO; /* no stream to place the pointer on yet */
    } else if (ev->action == MD_MOUSE_MOVE_REL) {
        double x = (double)g_in.width / 2.0;
        double y = (double)g_in.height / 2.0;
        double cur_x = 0.0;
        double cur_y = 0.0;
        if (current_pos(&cur_x, &cur_y)) {
            x = cur_x;
            y = cur_y;
        }
        st = move_to(x + (double)ev->x / REL_UNITS_PER_PX, y + (double)ev->y / REL_UNITS_PER_PX);
    } else if (!at_cursor) {
        st = move_to(clamp((double)ev->x, NORM_MAX) / NORM_MAX * (double)(g_in.width - 1u),
                     clamp((double)ev->y, NORM_MAX) / NORM_MAX * (double)(g_in.height - 1u));
    }

    if (st == MD_OK && (down || up)) {
        uint8_t button = ev->button;
        if (button == MD_BTN_NONE || button > MD_BTN_MIDDLE) {
            button = MD_BTN_LEFT;
            for (uint8_t b = MD_BTN_LEFT; up && b <= MD_BTN_MIDDLE; ++b) {
                if (!g_in.buttons[b]) continue;
                button = b;
                break;
            }
        }
        st = md_linux_notify_button(evdev_button(button), down);
        if (st == MD_OK) g_in.buttons[button] = down;
    }
    (void)pthread_mutex_unlock(&g_input_lock);
    return st;
}

MdStatus md_linux_inject_scroll(const MdScrollEvent *ev) {
    if (ev == NULL) return MD_ERR_INVALID_ARG;
    if (ev->dx_px == 0 && ev->dy_px == 0) return MD_OK;
    /* The wire's positive direction is up and left. */
    return md_linux_notify_axis(-(double)ev->dx_px, -(double)ev->dy_px);
}

void md_linux_wake_display(void) {
    (void)pthread_mutex_lock(&g_input_lock);
    uint64_t now = md_now_us();
    if (g_in.woke_us == 0u || now > g_in.woke_us + WAKE_INTERVAL_US) {
        /* Any pointer motion ends the compositor's idle state. */
        if (md_linux_notify_pointer_rel(1.0, 0.0) == MD_OK) {
            (void)md_linux_notify_pointer_rel(-1.0, 0.0);
            g_in.woke_us = now;
        }
    }
    (void)pthread_mutex_unlock(&g_input_lock);
}

void md_linux_release_held_inputs(void) {
    (void)pthread_mutex_lock(&g_input_lock);
    for (uint32_t key = 0u; key < HELD_KEYS; ++key) {
        if (g_in.keys[key]) (void)md_linux_notify_keycode(key, false);
        g_in.keys[key] = false;
    }
    for (uint8_t b = MD_BTN_LEFT; b <= MD_BTN_MIDDLE; ++b) {
        if (g_in.buttons[b]) (void)md_linux_notify_button(evdev_button(b), false);
        g_in.buttons[b] = false;
    }
    (void)pthread_mutex_unlock(&g_input_lock);
}

void md_linux_forget_held_inputs(void) {
    (void)pthread_mutex_lock(&g_input_lock);
    memset(&g_in, 0, sizeof(g_in));
    (void)pthread_mutex_unlock(&g_input_lock);
}

void md_linux_set_cursor_pos(int32_t x, int32_t y) {
    (void)pthread_mutex_lock(&g_input_lock);
    g_in.seen_x = x;
    g_in.seen_y = y;
    g_in.seen = true;
    (void)pthread_mutex_unlock(&g_input_lock);
}

void md_linux_set_display_size(uint16_t width, uint16_t height) {
    (void)pthread_mutex_lock(&g_input_lock);
    if (width != g_in.width || height != g_in.height) {
        g_in.width = width;
        g_in.height = height;
        g_in.valid = false;
        g_in.seen = false;
    }
    (void)pthread_mutex_unlock(&g_input_lock);
}

bool md_linux_get_cursor_norm(uint16_t *out_nx,
                              uint16_t *out_ny,
                              uint16_t *out_disp_w,
                              uint16_t *out_disp_h) {
    if (out_nx == NULL || out_ny == NULL || out_disp_w == NULL || out_disp_h == NULL) return false;
    (void)pthread_mutex_lock(&g_input_lock);
    double x = 0.0;
    double y = 0.0;
    bool ok = g_in.width > 1u && g_in.height > 1u && current_pos(&x, &y);
    if (ok) {
        double max_x = (double)(g_in.width - 1u);
        double max_y = (double)(g_in.height - 1u);
        *out_nx = (uint16_t)(clamp(x, max_x) / max_x * NORM_MAX + 0.5);
        *out_ny = (uint16_t)(clamp(y, max_y) / max_y * NORM_MAX + 0.5);
        *out_disp_w = g_in.width;
        *out_disp_h = g_in.height;
    }
    (void)pthread_mutex_unlock(&g_input_lock);
    return ok;
}

/* =========================================================================
 * Clipboard
 * ========================================================================= */

MdStatus md_linux_set_clipboard_text(const char *utf8_text, size_t len) {
    static const char *const mimes[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", NULL};
    if (utf8_text == NULL || len == 0u) return MD_ERR_INVALID_ARG;
    return md_linux_clipboard_set(mimes, (const uint8_t *)utf8_text, len);
}

MdStatus md_linux_set_clipboard_image(const uint8_t *img_bytes, size_t len) {
    static const uint8_t png_magic[4] = {0x89u, 'P', 'N', 'G'};
    static const uint8_t jpeg_magic[2] = {0xFFu, 0xD8u};
    static const char *const png[] = {"image/png", NULL};
    static const char *const jpeg[] = {"image/jpeg", NULL};
    if (img_bytes == NULL || len < sizeof(png_magic)) return MD_ERR_INVALID_ARG;
    if (memcmp(img_bytes, png_magic, sizeof(png_magic)) == 0) {
        return md_linux_clipboard_set(png, img_bytes, len);
    }
    if (memcmp(img_bytes, jpeg_magic, sizeof(jpeg_magic)) == 0) {
        return md_linux_clipboard_set(jpeg, img_bytes, len);
    }
    return MD_ERR_UNSUPPORTED;
}

MdStatus md_linux_set_clipboard_image_and_paste(const uint8_t *img_bytes, size_t len) {
    MdStatus st = md_linux_set_clipboard_image(img_bytes, len);
    return st == MD_OK ? md_linux_inject_macro(MD_MACRO_PASTE) : st;
}

RelayStatus host_clipboard_set_text(const char *utf8, size_t len, bool paste) {
    if (utf8 == NULL) return STATUS_ERR_INVALID;
    if (md_linux_set_clipboard_text(utf8, len) != MD_OK) return STATUS_ERR_IO;
    if (paste) (void)md_linux_inject_macro(MD_MACRO_PASTE);
    return STATUS_OK;
}

RelayStatus host_clipboard_set_image(const uint8_t *bytes, size_t len, bool paste) {
    if (bytes == NULL || len < 8u || len > MAX_CLIPBOARD_IMAGE_BYTES) return STATUS_ERR_INVALID;
    MdStatus st = paste ? md_linux_set_clipboard_image_and_paste(bytes, len)
                        : md_linux_set_clipboard_image(bytes, len);
    return st == MD_OK ? STATUS_OK : STATUS_ERR_IO;
}

RelayStatus host_paste_text_preserve_clipboard(const char *utf8, size_t len) {
    return md_linux_inject_text(utf8, len) == MD_OK ? STATUS_OK : STATUS_ERR_IO;
}
