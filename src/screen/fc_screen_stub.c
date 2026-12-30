/*
 * fastcontrol: Non-macOS / Screen-Disabled Stubs
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#include "types.h"
#include "screen/fc_gui.h"

#include <stdio.h>
#include <string.h>

ScreenHost *screen_host_create(
    Hub *hub,
    uint16_t udp_port,
    const char *home_dir,
    const char *host_name,
    const char *token_fp12
) {
    (void)hub;
    (void)udp_port;
    (void)home_dir;
    (void)host_name;
    (void)token_fp12;
    return NULL;
}

RelayStatus screen_host_start(ScreenHost *sh) {
    (void)sh;
    return STATUS_ERR_UNSUPPORTED;
}

void screen_host_stop(ScreenHost *sh) {
    (void)sh;
}

void screen_host_destroy(ScreenHost *sh) {
    (void)sh;
}

bool screen_host_available(const ScreenHost *sh) {
    (void)sh;
    return false;
}

uint16_t screen_host_udp_port(const ScreenHost *sh) {
    (void)sh;
    return 0u;
}

void screen_host_set_auto_sync_clipboard(ScreenHost *sh, bool enabled) {
    (void)sh;
    (void)enabled;
}

void screen_host_get_metrics(const ScreenHost *sh, ScreenHostMetrics *out) {
    (void)sh;
    if (out) {
        memset(out, 0, sizeof(*out));
    }
}

void screen_host_disconnect_session(ScreenHost *sh) {
    (void)sh;
}

RelayStatus screen_host_bootstrap_client(
    ScreenHost *sh,
    const char *client_x25519_b64,
    const char *client_ed25519_b64,
    const char *device_name,
    char host_x25519_b64[64],
    char host_ed25519_b64[64],
    uint64_t *out_seq_floor
) {
    (void)sh;
    (void)client_x25519_b64;
    (void)client_ed25519_b64;
    (void)device_name;
    if (host_x25519_b64) host_x25519_b64[0] = '\0';
    if (host_ed25519_b64) host_ed25519_b64[0] = '\0';
    if (out_seq_floor) *out_seq_floor = 0u;
    return STATUS_ERR_UNSUPPORTED;
}

RelayStatus screen_host_revoke_client(ScreenHost *sh, const char *client_x25519_b64) {
    (void)sh;
    (void)client_x25519_b64;
    return STATUS_ERR_UNSUPPORTED;
}

char *screen_host_windows_json(ScreenHost *sh, size_t *out_len) {
    (void)sh;
    if (out_len) *out_len = 0u;
    return NULL;
}

RelayStatus screen_host_focus_window(ScreenHost *sh, uint32_t window_id, bool crop, bool raise) {
    (void)sh;
    (void)window_id;
    (void)crop;
    (void)raise;
    return STATUS_ERR_UNSUPPORTED;
}

RelayStatus host_clipboard_set_text(const char *utf8, size_t len, bool paste) {
    (void)utf8;
    (void)len;
    (void)paste;
    return STATUS_ERR_UNSUPPORTED;
}

RelayStatus host_clipboard_set_image(const uint8_t *bytes, size_t len, bool paste) {
    (void)bytes;
    (void)len;
    (void)paste;
    return STATUS_ERR_UNSUPPORTED;
}

RelayStatus host_paste_text_preserve_clipboard(const char *utf8, size_t len) {
    (void)utf8;
    (void)len;
    return STATUS_ERR_UNSUPPORTED;
}

bool host_freefall_available(void) {
    return false;
}

void host_freefall_status(
    char *out_provider,
    size_t prov_cap,
    bool *out_running,
    char *out_state,
    size_t st_cap,
    char *out_detail,
    size_t det_cap
) {
    if (out_provider && prov_cap > 0u) (void)snprintf(out_provider, prov_cap, "chatgpt:");
    if (out_running) *out_running = false;
    if (out_state && st_cap > 0u) (void)snprintf(out_state, st_cap, "unavailable");
    if (out_detail && det_cap > 0u) out_detail[0] = '\0';
}

RelayStatus host_freefall_run_task(const char *utf8, size_t len) {
    (void)utf8;
    (void)len;
    return STATUS_ERR_UNSUPPORTED;
}

RelayStatus host_freefall_stop(void) {
    return STATUS_ERR_UNSUPPORTED;
}

RelayStatus host_freefall_set_provider(const char *provider, size_t len) {
    (void)provider;
    (void)len;
    return STATUS_ERR_UNSUPPORTED;
}

int host_run_menubar_app(Hub *hub, ScreenHost *sh) {
    (void)hub;
    (void)sh;
    return 1;
}

int host_run_desktop_app(Hub *hub, ScreenHost *sh, const RelayConfig *cfg) {
    (void)hub;
    (void)sh;
    (void)cfg;
    return 1;
}

int host_run_daemon_loop(int sig_read_fd, const RelayConfig *cfg) {
    (void)sig_read_fd;
    (void)cfg;
    return -1;
}

/* --- Native GUI Platform Stubs (ENABLE_SCREEN_HOST=OFF / Linux) --- */

bool fc_gui_platform_available(void) {
    return false;
}

const char *fc_gui_platform_coord_space_name(void) {
    return "unsupported";
}

void fc_gui_platform_get_permissions(bool *out_screen, bool *out_ax) {
    if (out_screen) *out_screen = false;
    if (out_ax) *out_ax = false;
}

bool fc_gui_platform_get_cursor_host(double *out_x, double *out_y) {
    if (out_x) *out_x = 0.0;
    if (out_y) *out_y = 0.0;
    return false;
}

FcGuiStatus fc_gui_platform_list_displays(FcGuiDisplayList *out_list) {
    if (out_list) {
        memset(out_list, 0, sizeof(*out_list));
        snprintf(out_list->coord_space_name, sizeof(out_list->coord_space_name), "unsupported");
    }
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_list_windows(FcGuiWindowList *out_list) {
    if (out_list) memset(out_list, 0, sizeof(*out_list));
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_detect_modals(uint32_t target_window_id, FcGuiModalList *out_modals) {
    (void)target_window_id;
    if (out_modals) memset(out_modals, 0, sizeof(*out_modals));
    return FC_GUI_OK;
}

FcGuiStatus fc_gui_platform_capture_frame(const FcGuiCaptureOpts *opts, FcGuiRawFrame *out_frame) {
    (void)opts;
    if (out_frame) memset(out_frame, 0, sizeof(*out_frame));
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_encode_image(const uint8_t *bgra,
                                         uint32_t width,
                                         uint32_t height,
                                         uint32_t stride,
                                         FcGuiImageFormat format,
                                         uint8_t jpeg_quality,
                                         FcGuiEncodedImage *out_img) {
    (void)bgra;
    (void)width;
    (void)height;
    (void)stride;
    (void)format;
    (void)jpeg_quality;
    if (out_img) memset(out_img, 0, sizeof(*out_img));
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_ocr(const FcGuiRawFrame *frame,
                                bool accurate,
                                const char *language_hint,
                                FcGuiOcrResult *out_ocr) {
    (void)frame;
    (void)accurate;
    (void)language_hint;
    if (out_ocr) {
        memset(out_ocr, 0, sizeof(*out_ocr));
        snprintf(out_ocr->engine, sizeof(out_ocr->engine), "none");
    }
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_ax_snapshot(const FcGuiAxQuery *query, FcGuiAxTree *out_tree) {
    (void)query;
    if (out_tree) memset(out_tree, 0, sizeof(*out_tree));
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_ax_at_point(double host_x,
                                        double host_y,
                                        FcGuiAxNode *out_node,
                                        uint32_t *out_window_id) {
    (void)host_x;
    (void)host_y;
    if (out_node) memset(out_node, 0, sizeof(*out_node));
    if (out_window_id) *out_window_id = 0u;
    return FC_GUI_ERR_UNSUPPORTED;
}

void fc_gui_platform_ax_release_ref(void *platform_ref) {
    (void)platform_ref;
}

FcGuiStatus fc_gui_platform_ax_validate_ref(const FcGuiAxNode *node,
                                            FcGuiRect *out_live_bounds,
                                            uint32_t *out_live_states) {
    (void)node;
    if (out_live_bounds) memset(out_live_bounds, 0, sizeof(*out_live_bounds));
    if (out_live_states) *out_live_states = 0u;
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_ax_perform(const FcGuiAxNode *node,
                                       const char *action_name,
                                       const char *opt_value_utf8,
                                       size_t opt_value_len,
                                       char method_used[32]) {
    (void)node;
    (void)action_name;
    (void)opt_value_utf8;
    (void)opt_value_len;
    if (method_used) method_used[0] = '\0';
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_focus_window(uint32_t window_id, bool raise_window) {
    (void)window_id;
    (void)raise_window;
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_mouse_move(double host_x, double host_y) {
    (void)host_x;
    (void)host_y;
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_mouse_button(double host_x,
                                         double host_y,
                                         uint8_t button,
                                         bool is_down,
                                         uint8_t click_count,
                                         uint8_t modifiers) {
    (void)host_x;
    (void)host_y;
    (void)button;
    (void)is_down;
    (void)click_count;
    (void)modifiers;
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_mouse_drag(double from_x,
                                       double from_y,
                                       double to_x,
                                       double to_y,
                                       uint8_t button,
                                       uint32_t duration_ms,
                                       uint8_t modifiers) {
    (void)from_x;
    (void)from_y;
    (void)to_x;
    (void)to_y;
    (void)button;
    (void)duration_ms;
    (void)modifiers;
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_scroll(double host_x,
                                   double host_y,
                                   bool has_point,
                                   int32_t dx_px,
                                   int32_t dy_px,
                                   uint8_t modifiers) {
    (void)host_x;
    (void)host_y;
    (void)has_point;
    (void)dx_px;
    (void)dy_px;
    (void)modifiers;
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_key_combo(uint16_t mac_keycode, uint8_t modifiers) {
    (void)mac_keycode;
    (void)modifiers;
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_type_text(const char *utf8,
                                      size_t len,
                                      FcGuiTextMethod method,
                                      bool sensitive,
                                      char method_used[32]) {
    (void)utf8;
    (void)len;
    (void)method;
    (void)sensitive;
    if (method_used) method_used[0] = '\0';
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_clipboard_get(char **out_utf8, size_t *out_len) {
    if (out_utf8) *out_utf8 = NULL;
    if (out_len) *out_len = 0u;
    return FC_GUI_ERR_UNSUPPORTED;
}

FcGuiStatus fc_gui_platform_clipboard_set(const char *utf8, size_t len) {
    (void)utf8;
    (void)len;
    return FC_GUI_ERR_UNSUPPORTED;
}

void fc_gui_platform_wake_display(void) {
}

void fc_gui_platform_release_held_inputs(void) {
}

void fc_gui_platform_shutdown(void) {
}
