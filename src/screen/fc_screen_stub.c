/*
 * fastcontrol: Non-macOS / Screen-Disabled Stubs
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#include "types.h"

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
