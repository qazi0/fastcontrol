#ifndef FASTCONTROL_SCREEN_FC_GUI_H
#define FASTCONTROL_SCREEN_FC_GUI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "types.h"
#include "screen/md_input.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Constants And Hard Bounds
 * ========================================================================= */

#define FC_GUI_API_VERSION          1u
#define FC_GUI_MAX_DISPLAYS         16u
#define FC_GUI_MAX_WINDOWS          128u
#define FC_GUI_MAX_MODALS           16u
#define FC_GUI_MAX_AX_NODES         1000u
#define FC_GUI_DEFAULT_AX_NODES     250u
#define FC_GUI_MAX_AX_DEPTH         32u
#define FC_GUI_DEFAULT_AX_DEPTH     12u
#define FC_GUI_DEFAULT_AX_BUDGET_MS 400u
#define FC_GUI_MAX_AX_BUDGET_MS     2500u
#define FC_GUI_MAX_BATCH_STEPS      16u
#define FC_GUI_MAX_WAIT_MS          15000u
#define FC_GUI_SNAPSHOT_CACHE_CAP   8u
#define FC_GUI_SNAPSHOT_TTL_MS      120000u
#define FC_GUI_MAX_BODY_BYTES       (256u * 1024u)
#define FC_GUI_MAX_IMAGE_DIM        4096u
#define FC_GUI_DEFAULT_MAX_WIDTH    1440u
#define FC_GUI_DEFAULT_JPEG_QUALITY 82u

#define FC_GUI_REF_CAP              16u
#define FC_GUI_SNAP_ID_CAP          32u
#define FC_GUI_HASH_HEX_CAP         17u
#define FC_GUI_NAME_CAP             192u
#define FC_GUI_VALUE_CAP            256u
#define FC_GUI_IDENT_CAP            128u
#define FC_GUI_ERR_CAP              256u
#define FC_GUI_MAX_OCR_LINES        256u
#define FC_GUI_OCR_TEXT_CAP         256u

/* =========================================================================
 * Status And Error Codes
 * ========================================================================= */

typedef enum FcGuiStatus {
    FC_GUI_OK                    = 0,
    FC_GUI_ERR_INVALID           = -1,
    FC_GUI_ERR_NOMEM             = -2,
    FC_GUI_ERR_IO                = -3,
    FC_GUI_ERR_UNSUPPORTED       = -4,
    FC_GUI_ERR_PERM_SCREEN       = -5,
    FC_GUI_ERR_PERM_AX           = -6,
    FC_GUI_ERR_NOT_FOUND         = -7,
    FC_GUI_ERR_SNAPSHOT_EXPIRED  = -8,
    FC_GUI_ERR_STALE_REF         = -9,
    FC_GUI_ERR_MODAL_BLOCKED     = -10,
    FC_GUI_ERR_NOT_ACTIONABLE    = -11,
    FC_GUI_ERR_SECURE_FIELD      = -12,
    FC_GUI_ERR_TIMEOUT           = -13,
    FC_GUI_ERR_BUSY              = -14,
    FC_GUI_ERR_NOT_MODIFIED      = -15,
    FC_GUI_ERR_CANCELLED         = -16
} FcGuiStatus;

const char *fc_gui_status_code_str(FcGuiStatus st);
int fc_gui_status_http_code(FcGuiStatus st);

/* =========================================================================
 * Geometry, Displays, Windows, And Coordinate Transform
 * ========================================================================= */

typedef enum FcGuiCoordSpace {
    FC_GUI_SPACE_HOST  = 0, /* macOS global points; Windows Per-Monitor-V2 physical pixels */
    FC_GUI_SPACE_IMAGE = 1, /* Returned image pixel coords [0..image_w-1, 0..image_h-1] */
    FC_GUI_SPACE_NORM  = 2  /* Normalized [0.0..1.0] across snapshot source rect */
} FcGuiCoordSpace;

typedef struct FcGuiRect {
    double x;
    double y;
    double w;
    double h;
} FcGuiRect;

typedef struct FcGuiTransform {
    char coord_space_name[24]; /* "macos_points" | "windows_physical_px" */
    double origin_x;           /* Host virtual desktop X of captured top-left */
    double origin_y;           /* Host virtual desktop Y of captured top-left (may be negative) */
    double source_w;           /* Captured width in host coordinates */
    double source_h;           /* Captured height in host coordinates */
    uint32_t backing_w;        /* Native backing pixel width before downscale */
    uint32_t backing_h;        /* Native backing pixel height before downscale */
    uint32_t image_w;          /* Output encoded image width in pixels */
    uint32_t image_h;          /* Output encoded image height in pixels */
    double dpi_scale;          /* backing_w / source_w (e.g. 2.0 on Retina, 1.5 on Win 150%) */
    uint32_t display_id;       /* 0 if virtual desktop or window */
    uint32_t window_id;        /* 0 if display/desktop */
    bool cropped;              /* True if window crop or region zoom */
} FcGuiTransform;

typedef struct FcGuiDisplayInfo {
    uint32_t display_id;
    char name[64];
    FcGuiRect bounds;          /* Host virtual desktop bounds (may have negative x/y) */
    FcGuiRect work_area;       /* Usable area excluding dock/taskbar/menubar */
    uint32_t backing_w;
    uint32_t backing_h;
    double dpi_scale;          /* macOS backingScaleFactor; Windows DPI / 96.0 */
    bool is_primary;
} FcGuiDisplayInfo;

typedef struct FcGuiDisplayList {
    FcGuiDisplayInfo items[FC_GUI_MAX_DISPLAYS];
    uint32_t count;
    FcGuiRect virtual_bounds;
    char coord_space_name[24];
} FcGuiDisplayList;

typedef struct FcGuiWindowInfo {
    uint32_t window_id;
    int32_t pid;
    uint32_t display_id;
    FcGuiRect bounds;
    bool is_focused;
    bool is_minimized;
    bool is_onscreen;
    bool is_coding_app;
    bool is_modal;
    char app_name[64];
    char bundle_or_exe[128];
    char title[192];
} FcGuiWindowInfo;

typedef struct FcGuiWindowList {
    FcGuiWindowInfo items[FC_GUI_MAX_WINDOWS];
    uint32_t count;
    uint32_t active_window_id;
    int32_t active_pid;
} FcGuiWindowList;

typedef struct FcGuiModalButton {
    char ref[FC_GUI_REF_CAP];
    char label[64];
    bool is_default;
    bool is_cancel;
    FcGuiRect bounds;
} FcGuiModalButton;

typedef struct FcGuiModalInfo {
    uint32_t window_id;
    uint32_t parent_window_id;
    int32_t pid;
    char kind[24];             /* "sheet" | "dialog" | "alert" | "system_prompt" */
    char app_name[64];
    char title[128];
    char message[256];
    FcGuiRect bounds;
    FcGuiModalButton buttons[8];
    uint32_t button_count;
} FcGuiModalInfo;

typedef struct FcGuiModalList {
    FcGuiModalInfo items[FC_GUI_MAX_MODALS];
    uint32_t count;
} FcGuiModalList;

/* =========================================================================
 * Normalized Cross-Platform Accessibility Tree
 * ========================================================================= */

typedef enum FcGuiRole {
    FC_ROLE_UNKNOWN = 0,
    FC_ROLE_WINDOW,
    FC_ROLE_DIALOG,
    FC_ROLE_SHEET,
    FC_ROLE_ALERT,
    FC_ROLE_PANE,
    FC_ROLE_GROUP,
    FC_ROLE_TOOLBAR,
    FC_ROLE_MENUBAR,
    FC_ROLE_MENU,
    FC_ROLE_MENUITEM,
    FC_ROLE_BUTTON,
    FC_ROLE_LINK,
    FC_ROLE_TEXTFIELD,
    FC_ROLE_TEXTAREA,
    FC_ROLE_SEARCHFIELD,
    FC_ROLE_PASSWORD,
    FC_ROLE_CHECKBOX,
    FC_ROLE_RADIO,
    FC_ROLE_SWITCH,
    FC_ROLE_COMBOBOX,
    FC_ROLE_LISTBOX,
    FC_ROLE_LISTITEM,
    FC_ROLE_TABLIST,
    FC_ROLE_TAB,
    FC_ROLE_TABLE,
    FC_ROLE_ROW,
    FC_ROLE_CELL,
    FC_ROLE_TREE,
    FC_ROLE_TREEITEM,
    FC_ROLE_SLIDER,
    FC_ROLE_SCROLLBAR,
    FC_ROLE_PROGRESSBAR,
    FC_ROLE_IMAGE,
    FC_ROLE_TEXT,
    FC_ROLE_HEADING,
    FC_ROLE_WEBAREA
} FcGuiRole;

const char *fc_gui_role_str(FcGuiRole role);
FcGuiRole fc_gui_role_from_str(const char *s);

#define FC_STATE_ENABLED    (1u << 0)
#define FC_STATE_FOCUSED    (1u << 1)
#define FC_STATE_CHECKED    (1u << 2)
#define FC_STATE_MIXED      (1u << 3)
#define FC_STATE_SELECTED   (1u << 4)
#define FC_STATE_EXPANDED   (1u << 5)
#define FC_STATE_READONLY   (1u << 6)
#define FC_STATE_PASSWORD   (1u << 7)
#define FC_STATE_MODAL      (1u << 8)
#define FC_STATE_OFFSCREEN  (1u << 9)
#define FC_STATE_BUSY       (1u << 10)
#define FC_STATE_DEFAULT    (1u << 11)

#define FC_ACT_PRESS        (1u << 0)
#define FC_ACT_SET_VALUE    (1u << 1)
#define FC_ACT_TOGGLE       (1u << 2)
#define FC_ACT_SELECT       (1u << 3)
#define FC_ACT_EXPAND       (1u << 4)
#define FC_ACT_FOCUS        (1u << 5)
#define FC_ACT_SCROLL       (1u << 6)
#define FC_ACT_SHOW_MENU    (1u << 7)

typedef enum FcGuiAxMode {
    FC_AX_MODE_INTERACTIVE = 0, /* Pruned interactive controls + key headings/text */
    FC_AX_MODE_COMPACT     = 1, /* Interactive + visible semantic text/labels */
    FC_AX_MODE_FULL        = 2  /* Full bounded tree including containers */
} FcGuiAxMode;

typedef struct FcGuiAxQuery {
    uint32_t window_id;         /* 0 = frontmost window */
    int32_t pid;                /* Optional override when window_id == 0 */
    FcGuiAxMode mode;
    uint32_t max_depth;         /* 0 -> FC_GUI_DEFAULT_AX_DEPTH */
    uint32_t max_nodes;         /* 0 -> FC_GUI_DEFAULT_AX_NODES */
    uint32_t budget_ms;         /* 0 -> FC_GUI_DEFAULT_AX_BUDGET_MS */
    bool activate_web_ax;       /* Default true: enable Electron/Chrome AX */
    bool include_offscreen;     /* Default false */
    FcGuiRole filter_role;      /* FC_ROLE_UNKNOWN = any */
    char name_contains[96];     /* Case-insensitive substring filter */
    char identifier[FC_GUI_IDENT_CAP];
} FcGuiAxQuery;

typedef struct FcGuiAxNode {
    uint32_t som_id;            /* 1..N when interactive/marked; 0 otherwise */
    char ref[FC_GUI_REF_CAP];   /* "e1".."eN" */
    int32_t parent_idx;         /* -1 for root */
    uint16_t depth;
    uint16_t child_index;
    FcGuiRole role;
    char raw_role[48];
    char subrole[48];
    char name[FC_GUI_NAME_CAP];
    char value[FC_GUI_VALUE_CAP]; /* Always "[REDACTED]" if FC_STATE_PASSWORD */
    char identifier[FC_GUI_IDENT_CAP]; /* AXIdentifier or UIA AutomationId */
    FcGuiRect bounds;           /* Canonical host coordinates */
    uint32_t states;            /* FC_STATE_* bitmask */
    uint32_t actions;           /* FC_ACT_* bitmask */
    bool is_interactive;
    /* Opaque platform token owned by snapshot (retained AXUIElementRef or UIA RuntimeId copy). */
    void *platform_ref;
} FcGuiAxNode;

typedef struct FcGuiAxTree {
    char snapshot_id[FC_GUI_SNAP_ID_CAP];
    uint64_t captured_at_ms;
    uint32_t window_id;
    int32_t pid;
    char app_name[64];
    char window_title[192];
    FcGuiRect window_bounds;
    bool truncated;
    bool budget_exceeded;
    bool web_ax_activated;
    uint32_t elapsed_ms;
    FcGuiAxNode *nodes;         /* Heap array of length count */
    uint32_t count;
    uint32_t capacity;
    FcGuiModalList modals;
} FcGuiAxTree;

/* =========================================================================
 * One-Shot Image Capture, Hashing, Diff, And Overlays
 * ========================================================================= */

typedef enum FcGuiImageFormat {
    FC_IMG_JPEG = 0,
    FC_IMG_PNG  = 1
} FcGuiImageFormat;

typedef enum FcGuiCaptureTarget {
    FC_CAP_PRIMARY_DISPLAY = 0,
    FC_CAP_DISPLAY_ID      = 1,
    FC_CAP_ALL_DISPLAYS    = 2,
    FC_CAP_WINDOW          = 3
} FcGuiCaptureTarget;

typedef struct FcGuiCaptureOpts {
    FcGuiCaptureTarget target;
    uint32_t display_id;
    uint32_t window_id;
    bool has_region;
    FcGuiRect region;           /* In host coordinates */
    uint32_t max_width;         /* 0 = native; default FC_GUI_DEFAULT_MAX_WIDTH */
    uint32_t max_height;        /* 0 = aspect-locked to max_width */
    FcGuiImageFormat format;
    uint8_t jpeg_quality;       /* 1..100, default 82 */
    bool include_os_cursor;     /* Usually false when overlay cursor crosshair is used */
    bool wake_display;          /* Default true */
} FcGuiCaptureOpts;

typedef struct FcGuiOverlayOpts {
    bool draw_grid;
    uint32_t grid_step;         /* 0 = auto (100 or 200) */
    FcGuiCoordSpace grid_space; /* FC_GUI_SPACE_IMAGE or FC_GUI_SPACE_HOST */
    bool draw_som;
    bool draw_cursor;
    double cursor_host_x;
    double cursor_host_y;
    bool cursor_valid;
} FcGuiOverlayOpts;

typedef struct FcGuiRawFrame {
    uint8_t *bgra;              /* Top-down contiguous 32bpp BGRA (caller frees via fc_gui_raw_frame_free) */
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    FcGuiTransform transform;
    uint64_t exact_hash;
    uint64_t dhash;
    char exact_hash_hex[FC_GUI_HASH_HEX_CAP];
    char dhash_hex[FC_GUI_HASH_HEX_CAP];
} FcGuiRawFrame;

typedef struct FcGuiFrameDiff {
    bool compared;
    bool changed;
    uint32_t dhash_distance;    /* 0..64 Hamming distance */
    double changed_pct;         /* 0.0..100.0 percentage of 16x16 tiles changed */
    FcGuiRect diff_bbox_host;   /* Bounding box of changed tiles in host coords */
    FcGuiRect diff_bbox_image;  /* Bounding box of changed tiles in image pixels */
} FcGuiFrameDiff;

typedef struct FcGuiEncodedImage {
    uint8_t *bytes;             /* Heap buffer, freed with free() */
    size_t len;
    FcGuiImageFormat format;
    const char *mime_type;      /* "image/jpeg" | "image/png" */
} FcGuiEncodedImage;

/* =========================================================================
 * Native Zero-Dependency OS OCR (Apple Vision / Windows.Media.Ocr)
 * ========================================================================= */

typedef struct FcGuiOcrLine {
    uint32_t id;                   /* 1..N */
    char text[FC_GUI_OCR_TEXT_CAP];
    FcGuiRect bounds;              /* Canonical host coordinates */
    double confidence;             /* 0.0..1.0 */
} FcGuiOcrLine;

typedef struct FcGuiOcrResult {
    FcGuiOcrLine *lines;           /* Heap array of length count */
    uint32_t count;
    uint32_t capacity;
    uint32_t elapsed_ms;
    char engine[32];               /* "apple_vision" | "windows_ocr" | "none" */
} FcGuiOcrResult;

/* =========================================================================
 * Actions, Wait Conditions, And Compound Workflows
 * ========================================================================= */

typedef enum FcGuiActionKind {
    FC_GUI_ACT_NONE = 0,
    FC_GUI_ACT_CLICK,
    FC_GUI_ACT_DOUBLE_CLICK,
    FC_GUI_ACT_RIGHT_CLICK,
    FC_GUI_ACT_HOVER,
    FC_GUI_ACT_MOUSE_DOWN,
    FC_GUI_ACT_MOUSE_UP,
    FC_GUI_ACT_DRAG,
    FC_GUI_ACT_SCROLL,
    FC_GUI_ACT_TYPE,
    FC_GUI_ACT_SET_VALUE,
    FC_GUI_ACT_KEY,
    FC_GUI_ACT_FOCUS_WINDOW,
    FC_GUI_ACT_AX_ACTION,
    FC_GUI_ACT_CLIPBOARD_GET,
    FC_GUI_ACT_CLIPBOARD_SET,
    FC_GUI_ACT_SLEEP
} FcGuiActionKind;

typedef enum FcGuiFocusPolicy {
    FC_FOCUS_AUTO     = 0, /* Try AX without stealing focus; raise before hardware input */
    FC_FOCUS_PRESERVE = 1, /* Restore previous frontmost window after act completes */
    FC_FOCUS_REQUIRE  = 2  /* Fail if target window is not focused */
} FcGuiFocusPolicy;

typedef enum FcGuiInputMode {
    FC_INPUT_AUTO     = 0, /* Native AX/UIA first, hardware fallback */
    FC_INPUT_AX       = 1, /* Strictly native AX/UIA (fail if unsupported) */
    FC_INPUT_HARDWARE = 2  /* Strictly synthesized OS mouse/keyboard */
} FcGuiInputMode;

typedef enum FcGuiTextMethod {
    FC_TEXT_AUTO       = 0, /* Paste for >24 chars/multiline/Unicode; keystrokes otherwise */
    FC_TEXT_PASTE      = 1, /* Preserve-clipboard Cmd/Ctrl+V */
    FC_TEXT_KEYSTROKES = 2, /* Direct Unicode keyboard events */
    FC_TEXT_AX_VALUE   = 3  /* Direct AXValue / UIA ValuePattern::SetValue */
} FcGuiTextMethod;

typedef struct FcGuiActionStep {
    FcGuiActionKind kind;
    char snapshot_id[FC_GUI_SNAP_ID_CAP];
    char ref[FC_GUI_REF_CAP];
    uint32_t window_id;
    char app_name[64];
    bool has_point;
    double x;
    double y;
    double to_x;
    double to_y;
    FcGuiCoordSpace space;
    uint8_t button;             /* MD_BTN_LEFT / RIGHT / MIDDLE */
    uint8_t click_count;
    uint8_t modifiers;          /* MD_MOD_* plus FC_MOD_PRIMARY below */
    int32_t dx;
    int32_t dy;
    uint32_t duration_ms;
    FcGuiInputMode mode;
    FcGuiTextMethod text_method;
    char ax_action[32];         /* "press" | "toggle" | "select" | "expand" | "focus" | "show_menu" */
    char key_combo[64];         /* e.g. "primary+s", "shift+tab", "enter" */
    char *text;                 /* Optional heap UTF-8 payload */
    size_t text_len;
    bool clear_first;
    bool submit;
    bool sensitive;
    bool allow_moved;
    bool rebind;                /* Default true */
} FcGuiActionStep;

#define FC_MOD_PRIMARY (1u << 7) /* Resolved to MD_MOD_CMD on macOS, MD_MOD_CTRL on Windows */

typedef struct FcGuiWaitSpec {
    bool enabled;
    uint32_t timeout_ms;        /* Default 3000, max FC_GUI_MAX_WAIT_MS */
    uint32_t settle_ms;         /* Quiet window (e.g. 150 ms with no screen/AX churn) */
    double min_screen_change_pct; /* >0: wait until screen changes >= pct vs pre-action frame */
    bool wait_ax_appear;
    bool wait_ax_disappear;
    bool wait_ocr_appear;
    FcGuiRole ax_role;
    char ax_name_contains[96];
    char ax_identifier[FC_GUI_IDENT_CAP];
    char ocr_appear[96];
    uint32_t window_id;
} FcGuiWaitSpec;

typedef struct FcGuiReturnSpec {
    bool return_ax;
    bool return_screenshot;
    bool ax_compact_text;
    FcGuiAxQuery ax_query;
    FcGuiCaptureOpts cap_opts;
    FcGuiOverlayOpts overlay_opts;
} FcGuiReturnSpec;

typedef struct FcGuiStepReport {
    bool ok;
    FcGuiStatus status;
    char method_used[32];       /* "ax_press" | "uia_invoke" | "hardware_click" | "paste" | ... */
    double resolved_host_x;
    double resolved_host_y;
    bool rebound;
    char detail[160];
} FcGuiStepReport;

/* =========================================================================
 * Platform Backend Contract (macOS / Windows / Stub)
 * ========================================================================= */

bool fc_gui_platform_available(void);
const char *fc_gui_platform_coord_space_name(void);
void fc_gui_platform_get_permissions(bool *out_screen, bool *out_ax);
bool fc_gui_platform_get_cursor_host(double *out_x, double *out_y);
FcGuiStatus fc_gui_platform_list_displays(FcGuiDisplayList *out_list);
FcGuiStatus fc_gui_platform_list_windows(FcGuiWindowList *out_list);
FcGuiStatus fc_gui_platform_detect_modals(uint32_t target_window_id, FcGuiModalList *out_modals);

/* One-shot capture returning top-down 32bpp BGRA in out_frame (zero UDP stream startup). */
FcGuiStatus fc_gui_platform_capture_frame(const FcGuiCaptureOpts *opts, FcGuiRawFrame *out_frame);

/* Native image encoding (ImageIO on macOS, WIC on Windows). */
FcGuiStatus fc_gui_platform_encode_image(const uint8_t *bgra,
                                         uint32_t width,
                                         uint32_t height,
                                         uint32_t stride,
                                         FcGuiImageFormat format,
                                         uint8_t jpeg_quality,
                                         FcGuiEncodedImage *out_img);

/* Native zero-dependency OS OCR (Apple Vision on macOS, Windows.Media.Ocr on Windows). */
FcGuiStatus fc_gui_platform_ocr(const FcGuiRawFrame *frame,
                                bool accurate,
                                const char *language_hint,
                                FcGuiOcrResult *out_ocr);
void fc_gui_ocr_result_free(FcGuiOcrResult *ocr);

/* Accessibility snapshot, point hit-test, ref lifecycle, and native AX/UIA actions. */
FcGuiStatus fc_gui_platform_ax_snapshot(const FcGuiAxQuery *query, FcGuiAxTree *out_tree);
FcGuiStatus fc_gui_platform_ax_at_point(double host_x,
                                        double host_y,
                                        FcGuiAxNode *out_node,
                                        uint32_t *out_window_id);
void fc_gui_platform_ax_release_ref(void *platform_ref);

/* Validate live ref or re-query live bbox/state; returns FC_GUI_ERR_STALE_REF if invalid. */
FcGuiStatus fc_gui_platform_ax_validate_ref(const FcGuiAxNode *node,
                                            FcGuiRect *out_live_bounds,
                                            uint32_t *out_live_states);
FcGuiStatus fc_gui_platform_ax_perform(const FcGuiAxNode *node,
                                       const char *action_name,
                                       const char *opt_value_utf8,
                                       size_t opt_value_len,
                                       char method_used[32]);

/* Direct host-coordinate hardware injection (multi-monitor negative-coord safe). */
FcGuiStatus fc_gui_platform_focus_window(uint32_t window_id, bool raise_window);
FcGuiStatus fc_gui_platform_mouse_move(double host_x, double host_y);
FcGuiStatus fc_gui_platform_mouse_button(double host_x,
                                         double host_y,
                                         uint8_t button,
                                         bool is_down,
                                         uint8_t click_count,
                                         uint8_t modifiers);
FcGuiStatus fc_gui_platform_mouse_drag(double from_x,
                                       double from_y,
                                       double to_x,
                                       double to_y,
                                       uint8_t button,
                                       uint32_t duration_ms,
                                       uint8_t modifiers);
FcGuiStatus fc_gui_platform_scroll(double host_x,
                                   double host_y,
                                   bool has_point,
                                   int32_t dx_px,
                                   int32_t dy_px,
                                   uint8_t modifiers);
FcGuiStatus fc_gui_platform_key_combo(uint16_t mac_keycode, uint8_t modifiers);
FcGuiStatus fc_gui_platform_type_text(const char *utf8,
                                      size_t len,
                                      FcGuiTextMethod method,
                                      bool sensitive,
                                      char method_used[32]);
FcGuiStatus fc_gui_platform_clipboard_get(char **out_utf8, size_t *out_len);
FcGuiStatus fc_gui_platform_clipboard_set(const char *utf8, size_t len);
void fc_gui_platform_wake_display(void);
void fc_gui_platform_release_held_inputs(void);
void fc_gui_platform_shutdown(void);

/* =========================================================================
 * Portable C17 Image, Hash, Diff, And Overlay Core (src/gui/fc_gui_image.c)
 * ========================================================================= */

void fc_gui_raw_frame_free(FcGuiRawFrame *frame);
void fc_gui_encoded_image_free(FcGuiEncodedImage *img);
void fc_gui_ax_tree_free(FcGuiAxTree *tree);

/* Crop region in host coords and/or aspect-preserving downscale into dst (updates transform). */
FcGuiStatus fc_gui_image_crop_and_scale(const FcGuiRawFrame *src,
                                        bool has_region,
                                        FcGuiRect region_host,
                                        uint32_t max_width,
                                        uint32_t max_height,
                                        FcGuiRawFrame *dst);

/* Compute exact BLAKE2b-64 hash and 64-bit 9x8 dHash over BGRA pixels. */
void fc_gui_image_compute_hashes(FcGuiRawFrame *frame);
uint32_t fc_gui_dhash_distance(uint64_t a, uint64_t b);

/* 16x16 tile diff between two same-dimension BGRA frames (or resampled comparison). */
void fc_gui_image_diff(const FcGuiRawFrame *prev,
                       const FcGuiRawFrame *curr,
                       FcGuiFrameDiff *out_diff);

/* Draw ruler grid, SoM numbered badges synced with tree->nodes, and cursor crosshair in-place. */
void fc_gui_image_draw_overlays(FcGuiRawFrame *frame,
                                const FcGuiOverlayOpts *opts,
                                const FcGuiAxTree *opt_tree);

/* Exact coordinate mapping helpers. */
bool fc_gui_transform_to_host(const FcGuiTransform *tr,
                              FcGuiCoordSpace space,
                              double in_x,
                              double in_y,
                              double *out_host_x,
                              double *out_host_y);
bool fc_gui_transform_host_to_image(const FcGuiTransform *tr,
                                    double host_x,
                                    double host_y,
                                    double *out_img_x,
                                    double *out_img_y);

/* Key combo string parser (e.g. "primary+shift+p" -> mac_keycode + MD_MOD_* / FC_MOD_PRIMARY). */
bool fc_gui_parse_key_combo(const char *combo, uint16_t *out_mac_keycode, uint8_t *out_modifiers);

/* =========================================================================
 * Core Engine And HTTP Endpoint Handlers (src/gui/fc_gui_core.c)
 * ========================================================================= */

FcGuiEngine *fc_gui_engine_create(Hub *hub);
void fc_gui_engine_destroy(FcGuiEngine *eng);

/* Format AX tree into compact Playwright-style indented text ("[e7] button \"Save\" (557,165 52x27)"). */
char *fc_gui_ax_format_compact(const FcGuiAxTree *tree, size_t *out_len);

void handle_gui_status_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_displays_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_windows_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_screenshot_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_ax_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_ocr_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_inspect_get(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_observe_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_act_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);
void handle_gui_wait_post(Hub *hub, const HttpRequest *req, HttpResponse *resp);

/* =========================================================================
 * Portable Client, CLI, And MCP Server (src/gui/fc_gui_{client,cli,mcp}.c)
 * ========================================================================= */

typedef struct FcGuiServerEntry {
    char id[64];
    char name[128];
    char url[256];
    char alts[8][256];
    size_t alt_count;
    char token[128];
    char pin[65];               /* 64-char lowercase SPKI SHA-256 hex, or empty for loopback HTTP */
    bool is_local;
} FcGuiServerEntry;

typedef struct FcGuiHttpResp {
    int status;
    char content_type[128];
    char etag[64];
    char header_snapshot_id[FC_GUI_SNAP_ID_CAP];
    char header_frame_hash[FC_GUI_HASH_HEX_CAP];
    char header_dhash[FC_GUI_HASH_HEX_CAP];
    FcGuiTransform header_transform;
    double header_changed_pct;
    uint8_t *body;
    size_t body_len;
} FcGuiHttpResp;

size_t fc_gui_client_discover_servers(const char *home_dir,
                                      int default_port,
                                      FcGuiServerEntry *out_entries,
                                      size_t max_entries);
bool fc_gui_client_resolve_target(const char *home_dir,
                                  int default_port,
                                  const char *target_selector,
                                  const char *explicit_url,
                                  const char *explicit_token,
                                  const char *explicit_pin,
                                  FcGuiServerEntry *out_entry,
                                  char *err_buf,
                                  size_t err_cap);
FcGuiStatus fc_gui_client_request(const FcGuiServerEntry *target,
                                  const char *method,
                                  const char *path_and_query,
                                  const char *content_type,
                                  const char *if_none_match,
                                  const uint8_t *body,
                                  size_t body_len,
                                  uint32_t timeout_ms,
                                  bool allow_insecure_tls,
                                  FcGuiHttpResp *out_resp,
                                  char *err_buf,
                                  size_t err_cap);
void fc_gui_http_resp_free(FcGuiHttpResp *resp);

int fc_gui_cli_main(int argc, char **argv);
int fc_mcp_main(int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_FC_GUI_H */
