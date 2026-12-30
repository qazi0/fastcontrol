#ifndef FASTCONTROL_SCREEN_MD_INPUT_H
#define FASTCONTROL_SCREEN_MD_INPUT_H

#include "screen/md_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum MdMouseAction {
    MD_MOUSE_MOVE_ABS       = 1,
    MD_MOUSE_MOVE_REL       = 2,
    MD_MOUSE_DOWN           = 3,
    MD_MOUSE_UP             = 4,
    MD_MOUSE_DOWN_AT_CURSOR = 5,
    MD_MOUSE_UP_AT_CURSOR   = 6
} MdMouseAction;

typedef enum MdMouseButton {
    MD_BTN_NONE   = 0,
    MD_BTN_LEFT   = 1,
    MD_BTN_RIGHT  = 2,
    MD_BTN_MIDDLE = 3
} MdMouseButton;

/* Modifier bitmask matching macOS modifiers cleanly across wire. */
#define MD_MOD_SHIFT (1u << 0)
#define MD_MOD_CTRL  (1u << 1)
#define MD_MOD_OPT   (1u << 2)
#define MD_MOD_CMD   (1u << 3)
#define MD_MOD_FN    (1u << 4)

typedef struct MdMouseEvent {
    uint8_t action;
    uint8_t button;
    uint8_t click_count;
    uint8_t modifiers;
    /* Normalized [0..65535] for absolute coordinates, or signed delta * 16 for relative. */
    int32_t x;
    int32_t y;
} MdMouseEvent;

typedef struct MdScrollEvent {
    int32_t dx_px;
    int32_t dy_px;
    uint8_t modifiers;
    uint8_t phase; /* 0 = discrete/scroll, 1 = began, 2 = changed, 3 = ended */
} MdScrollEvent;

typedef struct MdKeyEvent {
    uint16_t mac_keycode; /* macOS virtual kVK_* keycode */
    uint8_t is_down;
    uint8_t modifiers;
} MdKeyEvent;

typedef enum MdMacroKind {
    MD_MACRO_APPROVE_ENTER    = 1,
    MD_MACRO_INTERRUPT_ESC    = 2,
    MD_MACRO_STOP_CTRL_C      = 3,
    MD_MACRO_SPACE_LEFT       = 4,
    MD_MACRO_SPACE_RIGHT      = 5,
    MD_MACRO_MISSION_CONTROL  = 6,
    MD_MACRO_APP_SWITCH       = 7,
    MD_MACRO_SPOTLIGHT        = 8,
    MD_MACRO_COPY             = 9,
    MD_MACRO_PASTE            = 10,
    MD_MACRO_UNDO             = 11,
    MD_MACRO_CMD_K            = 12,
    MD_MACRO_ZOOM_CARET       = 13,
    MD_MACRO_ENTER            = 14
} MdMacroKind;

typedef struct MdFocusWindowCmd {
    uint32_t window_id; /* 0 = full desktop */
    uint8_t crop_to_window;
    uint8_t raise_window;
} MdFocusWindowCmd;

typedef enum MdAndroidAction {
    MD_ANDROID_ACTION_BACK          = 1,
    MD_ANDROID_ACTION_HOME          = 2,
    MD_ANDROID_ACTION_RECENTS       = 3,
    MD_ANDROID_ACTION_WAKE          = 4,
    MD_ANDROID_ACTION_POWER         = 5,
    MD_ANDROID_ACTION_SCREEN_OFF    = 6, /* arg: 0=on, 1=off, 2=toggle */
    MD_ANDROID_ACTION_VOLUME_UP     = 7,
    MD_ANDROID_ACTION_VOLUME_DOWN   = 8,
    MD_ANDROID_ACTION_NOTIFICATIONS = 9
} MdAndroidAction;

#define MD_ANDROID_SCREEN_ON       0u
#define MD_ANDROID_SCREEN_OFF      1u
#define MD_ANDROID_SCREEN_TOGGLE   2u

#define MD_ANDROID_CAPTURE_UNKNOWN 0u
#define MD_ANDROID_CAPTURE_TURBO   1u
#define MD_ANDROID_CAPTURE_TIER2   2u

#define MD_ANDROID_ACTION_WIRE_LEN 2u
#define MD_ANDROID_STATE_WIRE_LEN  4u

typedef struct MdAndroidActionCmd {
    uint8_t action_id;
    uint8_t arg;
} MdAndroidActionCmd;

typedef struct MdAndroidStateMsg {
    uint8_t screen_off;   /* 0 = normal display power, 1 = physical screen off */
    uint8_t capture_mode; /* MD_ANDROID_CAPTURE_* (1=turbo, 2=tier2) */
    uint8_t locked;       /* 0 = unlocked, 1 = keyguard locked */
    uint8_t reserved;     /* 0 */
} MdAndroidStateMsg;

MdStatus md_input_encode_mouse(const MdMouseEvent *ev, uint8_t *out, size_t cap, size_t *out_len);
MdStatus md_input_decode_mouse(const uint8_t *in, size_t len, MdMouseEvent *ev);

MdStatus md_input_encode_scroll(const MdScrollEvent *ev, uint8_t *out, size_t cap, size_t *out_len);
MdStatus md_input_decode_scroll(const uint8_t *in, size_t len, MdScrollEvent *ev);

MdStatus md_input_encode_key(const MdKeyEvent *ev, uint8_t *out, size_t cap, size_t *out_len);
MdStatus md_input_decode_key(const uint8_t *in, size_t len, MdKeyEvent *ev);

MdStatus md_input_encode_macro(MdMacroKind kind, uint8_t *out, size_t cap, size_t *out_len);
MdStatus md_input_decode_macro(const uint8_t *in, size_t len, MdMacroKind *kind);

MdStatus md_input_encode_focus_window(const MdFocusWindowCmd *cmd, uint8_t *out, size_t cap, size_t *out_len);
MdStatus md_input_decode_focus_window(const uint8_t *in, size_t len, MdFocusWindowCmd *cmd);

MdStatus md_input_encode_android_action(const MdAndroidActionCmd *cmd,
                                        uint8_t *out,
                                        size_t cap,
                                        size_t *out_len);
MdStatus md_input_decode_android_action(const uint8_t *in,
                                        size_t len,
                                        MdAndroidActionCmd *cmd);

MdStatus md_input_encode_android_state(const MdAndroidStateMsg *state,
                                       uint8_t *out,
                                       size_t cap,
                                       size_t *out_len);
MdStatus md_input_decode_android_state(const uint8_t *in,
                                       size_t len,
                                       MdAndroidStateMsg *state);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_MD_INPUT_H */
