/*
 * fastcontrol: Native C17 GUI Observation And Automation CLI (`fastcontrol gui`)
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "screen/fc_gui.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#define FC_CLI_MAX_INPUT_BYTES (2u * 1024u * 1024u)
#define FC_CLI_MAX_IMAGE_BYTES (32u * 1024u * 1024u)

typedef struct CliGlobal {
    const char *target;
    const char *url;
    const char *token;
    const char *token_file;
    const char *pin;
    int port;
    uint32_t timeout_ms;
    bool insecure;
    bool json;
    bool quiet;
    bool help;
    char loaded_token[128];
} CliGlobal;

static void trim_inplace(char *s) {
    if (!s) {
        return;
    }
    char *start = s;
    while (*start != '\0' && isspace((unsigned char)*start)) {
        start++;
    }
    size_t len = strlen(start);
    while (len > 0u && isspace((unsigned char)start[len - 1u])) {
        len--;
    }
    if (start != s) {
        memmove(s, start, len);
    }
    s[len] = '\0';
}

static bool parse_u32_str(const char *s, uint32_t *out) {
    if (!s || s[0] == '\0' || s[0] == '-' || !out) {
        return false;
    }
    errno = 0;
    char *endp = NULL;
    unsigned long v = strtoul(s, &endp, 10);
    if (errno != 0 || !endp || *endp != '\0' || v > UINT32_MAX) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

static bool parse_i32_str(const char *s, int32_t *out) {
    if (!s || s[0] == '\0' || !out) {
        return false;
    }
    errno = 0;
    char *endp = NULL;
    long v = strtol(s, &endp, 10);
    if (errno != 0 || !endp || *endp != '\0' || v < INT32_MIN || v > INT32_MAX) {
        return false;
    }
    *out = (int32_t)v;
    return true;
}

static bool parse_double_str(const char *s, double *out) {
    if (!s || s[0] == '\0' || !out) {
        return false;
    }
    errno = 0;
    char *endp = NULL;
    double v = strtod(s, &endp);
    if (errno != 0 || !endp || *endp != '\0' || !isfinite(v)) {
        return false;
    }
    *out = v;
    return true;
}

static bool parse_point_pair(const char *s, double *out_x, double *out_y) {
    if (!s || !out_x || !out_y) {
        return false;
    }
    const char *comma = strchr(s, ',');
    if (!comma || strchr(comma + 1, ',') != NULL) {
        return false;
    }
    char a[64];
    size_t alen = (size_t)(comma - s);
    if (alen == 0u || alen >= sizeof(a)) {
        return false;
    }
    memcpy(a, s, alen);
    a[alen] = '\0';
    return parse_double_str(a, out_x) && parse_double_str(comma + 1, out_y);
}

static bool parse_rect_quad(const char *s, double *x, double *y, double *w, double *h) {
    if (!s || !x || !y || !w || !h) {
        return false;
    }
    char buf[192];
    size_t len = strlen(s);
    if (len == 0u || len >= sizeof(buf)) {
        return false;
    }
    memcpy(buf, s, len + 1u);
    char *parts[4];
    char *p = buf;
    for (int i = 0; i < 4; i++) {
        parts[i] = p;
        char *c = strchr(p, ',');
        if (i < 3) {
            if (!c) {
                return false;
            }
            *c = '\0';
            p = c + 1;
        } else if (c != NULL) {
            return false;
        }
    }
    return parse_double_str(parts[0], x) &&
           parse_double_str(parts[1], y) &&
           parse_double_str(parts[2], w) &&
           parse_double_str(parts[3], h) &&
           *w > 0.0 && *h > 0.0;
}

static bool match_opt_val(int argc, char **argv, int *idx, const char *name, const char **out_val) {
    const char *arg = argv[*idx];
    size_t nlen = strlen(name);
    if (strcmp(arg, name) == 0) {
        if (*idx + 1 >= argc) {
            fprintf(stderr, "Missing value for %s\n", name);
            return false;
        }
        *out_val = argv[++(*idx)];
        return true;
    }
    if (strncmp(arg, name, nlen) == 0 && arg[nlen] == '=') {
        *out_val = arg + nlen + 1;
        return true;
    }
    return false;
}

static bool is_opt_name(const char *arg, const char *name) {
    size_t nlen = strlen(name);
    return strcmp(arg, name) == 0 || (strncmp(arg, name, nlen) == 0 && arg[nlen] == '=');
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return (int)(c - 'a' + 26);
    if (c >= '0' && c <= '9') return (int)(c - '0' + 52);
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static uint8_t *cli_base64_decode(const char *src, size_t src_len, size_t max_bytes, size_t *out_len) {
    if (out_len) {
        *out_len = 0u;
    }
    if (!src || src_len == 0u) {
        return NULL;
    }
    size_t est = (src_len / 4u + 1u) * 3u;
    if (est > max_bytes + 4u) {
        est = max_bytes + 4u;
    }
    uint8_t *out = (uint8_t *)malloc(est + 1u);
    if (!out) {
        return NULL;
    }
    size_t o = 0u;
    uint32_t acc = 0u;
    int bits = 0;
    for (size_t i = 0u; i < src_len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (isspace(c)) {
            continue;
        }
        if (c == '=') {
            break;
        }
        int v = b64_val(c);
        if (v < 0) {
            free(out);
            return NULL;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= max_bytes) {
                free(out);
                return NULL;
            }
            out[o++] = (uint8_t)((acc >> bits) & 0xffu);
        }
    }
    out[o] = 0u;
    if (out_len) {
        *out_len = o;
    }
    return out;
}

static bool cli_write_binary_out(const char *path, const uint8_t *data, size_t len) {
    if (!path || path[0] == '\0') {
        return false;
    }
    if (strcmp(path, "-") == 0) {
#ifdef _WIN32
        (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
        if (len > 0u && fwrite(data, 1u, len, stdout) != len) {
            return false;
        }
        fflush(stdout);
        return true;
    }
    return write_file_atomic(path, data, len, 0644u);
}

static bool cli_read_file_or_stdin(const char *path, size_t max_bytes, uint8_t **out_data, size_t *out_len) {
    if (!path || !out_data || !out_len) {
        return false;
    }
    *out_data = NULL;
    *out_len = 0u;
    if (strcmp(path, "-") != 0) {
        return read_file_bounded(path, max_bytes, out_data, out_len);
    }
    StrBuf sb;
    strbuf_init(&sb);
    uint8_t tmp[4096];
    for (;;) {
        size_t n = fread(tmp, 1u, sizeof(tmp), stdin);
        if (n > 0u) {
            if (sb.len + n > max_bytes) {
                strbuf_free(&sb);
                return false;
            }
            if (!strbuf_append(&sb, tmp, n)) {
                strbuf_free(&sb);
                return false;
            }
        }
        if (n < sizeof(tmp)) {
            if (ferror(stdin)) {
                strbuf_free(&sb);
                return false;
            }
            break;
        }
    }
    if (!sb.data) {
        uint8_t *empty = (uint8_t *)calloc(1u, 1u);
        if (!empty) {
            return false;
        }
        *out_data = empty;
        *out_len = 0u;
        return true;
    }
    *out_data = (uint8_t *)sb.data;
    *out_len = sb.len;
    return true;
}

static bool query_append_kv(StrBuf *q, const char *key, const char *val) {
    if (!q || !key || !val) {
        return false;
    }
    char enc[1024];
    if (!url_encode(val, enc, sizeof(enc))) {
        return false;
    }
    const char *sep = (strchr(q->data ? q->data : "", '?') != NULL) ? "&" : "?";
    return strbuf_append_str(q, sep) &&
           strbuf_append_str(q, key) &&
           strbuf_append_str(q, "=") &&
           strbuf_append_str(q, enc);
}

static bool query_append_u32(StrBuf *q, const char *key, uint32_t val) {
    char buf[32];
    (void)snprintf(buf, sizeof(buf), "%u", val);
    return query_append_kv(q, key, buf);
}

static bool query_append_double(StrBuf *q, const char *key, double val) {
    char buf[64];
    (void)snprintf(buf, sizeof(buf), "%.6g", val);
    return query_append_kv(q, key, buf);
}

static int exit_code_for_result(FcGuiStatus st, int http_status) {
    if (st == FC_GUI_ERR_TIMEOUT) {
        return 6;
    }
    if (st != FC_GUI_OK) {
        return 1;
    }
    if (http_status == 200 || http_status == 204) {
        return 0;
    }
    if (http_status == 304) {
        return 3;
    }
    if (http_status == 409) {
        return 4;
    }
    if (http_status == 403) {
        return 5;
    }
    if (http_status == 504) {
        return 6;
    }
    return 1;
}

static void print_raw_json_stdout(const uint8_t *body, size_t body_len) {
    if (body && body_len > 0u) {
        (void)fwrite(body, 1u, body_len, stdout);
        if (body[body_len - 1u] != '\n') {
            (void)fputc('\n', stdout);
        }
    } else {
        (void)fputs("{}\n", stdout);
    }
    fflush(stdout);
}

static void report_http_error(const CliGlobal *g, const FcGuiHttpResp *resp) {
    if (g->json) {
        if (resp->body && resp->body_len > 0u) {
            print_raw_json_stdout(resp->body, resp->body_len);
        } else {
            printf("{\"ok\":false,\"status\":%d}\n", resp->status);
            fflush(stdout);
        }
        return;
    }

    yyjson_doc *doc = (resp->body && resp->body_len > 0u)
        ? yyjson_read((const char *)resp->body, resp->body_len, 0)
        : NULL;
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        const char *code = yyjson_get_str(yyjson_obj_get(root, "code"));
        const char *err = yyjson_get_str(yyjson_obj_get(root, "error"));
        fprintf(stderr, "HTTP %d%s%s: %s\n",
                resp->status,
                (code && code[0]) ? " " : "",
                (code && code[0]) ? code : "",
                (err && err[0]) ? err : "Request failed");
        yyjson_val *modals = yyjson_obj_get(root, "modals");
        if (modals && yyjson_is_arr(modals) && yyjson_arr_size(modals) > 0u) {
            size_t idx = 0u;
            size_t max_i = 0u;
            yyjson_val *m = NULL;
            yyjson_arr_foreach(modals, idx, max_i, m) {
                const char *app = yyjson_get_str(yyjson_obj_get(m, "appName"));
                const char *title = yyjson_get_str(yyjson_obj_get(m, "title"));
                const char *msg = yyjson_get_str(yyjson_obj_get(m, "message"));
                fprintf(stderr, "  Blocking Modal: %s %s %s\n",
                        app ? app : "",
                        title ? title : "",
                        msg ? msg : "");
            }
        }
        yyjson_doc_free(doc);
    } else {
        fprintf(stderr, "HTTP %d: Request failed\n", resp->status);
    }
}

static bool save_base64_image_from_json(yyjson_val *root, const char *out_path, bool is_inspect) {
    if (!root || !out_path || out_path[0] == '\0') {
        return true;
    }
    const char *b64 = NULL;
    if (is_inspect) {
        b64 = yyjson_get_str(yyjson_obj_get(root, "cropImageBase64"));
    } else {
        yyjson_val *img = yyjson_obj_get(root, "image");
        if (img && yyjson_is_obj(img)) {
            if (yyjson_get_bool(yyjson_obj_get(img, "omitted"))) {
                return true;
            }
            b64 = yyjson_get_str(yyjson_obj_get(img, "base64"));
        }
    }
    if (!b64 || b64[0] == '\0') {
        return true;
    }
    size_t raw_len = 0u;
    uint8_t *raw = cli_base64_decode(b64, strlen(b64), FC_CLI_MAX_IMAGE_BYTES, &raw_len);
    if (!raw) {
        fprintf(stderr, "Failed to decode base64 image payload\n");
        return false;
    }
    bool ok = cli_write_binary_out(out_path, raw, raw_len);
    free(raw);
    if (!ok) {
        fprintf(stderr, "Failed to write image to %s\n", out_path);
    }
    return ok;
}

static bool resolve_cli_target(const CliGlobal *g, FcGuiServerEntry *out_entry) {
    const char *tok = g->token;
    if ((!tok || tok[0] == '\0') && g->loaded_token[0] != '\0') {
        tok = g->loaded_token;
    }
    char err_buf[FC_GUI_ERR_CAP];
    err_buf[0] = '\0';
    if (!fc_gui_client_resolve_target(NULL, g->port, g->target, g->url, tok, g->pin,
                                      out_entry, err_buf, sizeof(err_buf))) {
        if (g->json) {
            yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
            if (doc) {
                yyjson_mut_val *r = yyjson_mut_obj(doc);
                yyjson_mut_doc_set_root(doc, r);
                yyjson_mut_obj_add_bool(doc, r, "ok", false);
                yyjson_mut_obj_add_str(doc, r, "code", "target_not_found");
                yyjson_mut_obj_add_str(doc, r, "error", err_buf[0] ? err_buf : "Failed to resolve target");
                size_t jlen = 0u;
                char *js = yyjson_mut_to_str(doc, &jlen);
                yyjson_mut_doc_free(doc);
                if (js) {
                    print_raw_json_stdout((const uint8_t *)js, jlen);
                    free(js);
                }
            }
        } else {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "Failed to resolve target");
        }
        return false;
    }
    return true;
}

static int perform_request(
    const CliGlobal *g,
    const FcGuiServerEntry *target,
    const char *method,
    const char *path_and_query,
    const char *content_type,
    const char *if_none_match,
    const uint8_t *body,
    size_t body_len,
    uint32_t timeout_override_ms,
    FcGuiHttpResp *out_resp
) {
    uint32_t to_ms = timeout_override_ms > 0u ? timeout_override_ms : g->timeout_ms;
    char err_buf[FC_GUI_ERR_CAP];
    err_buf[0] = '\0';
    FcGuiStatus st = fc_gui_client_request(
        target,
        method,
        path_and_query,
        content_type,
        if_none_match,
        body,
        body_len,
        to_ms,
        g->insecure,
        out_resp,
        err_buf,
        sizeof(err_buf)
    );
    if (st != FC_GUI_OK) {
        if (g->json) {
            yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
            if (doc) {
                yyjson_mut_val *r = yyjson_mut_obj(doc);
                yyjson_mut_doc_set_root(doc, r);
                yyjson_mut_obj_add_bool(doc, r, "ok", false);
                yyjson_mut_obj_add_str(doc, r, "code", st == FC_GUI_ERR_TIMEOUT ? "timeout" : "transport_error");
                yyjson_mut_obj_add_str(doc, r, "error", err_buf[0] ? err_buf : "Request failed");
                size_t jlen = 0u;
                char *js = yyjson_mut_to_str(doc, &jlen);
                yyjson_mut_doc_free(doc);
                if (js) {
                    print_raw_json_stdout((const uint8_t *)js, jlen);
                    free(js);
                }
            }
        } else {
            fprintf(stderr, "Error: %s\n", err_buf[0] ? err_buf : "Request failed");
        }
        return exit_code_for_result(st, 0);
    }
    return exit_code_for_result(FC_GUI_OK, out_resp->status);
}

static void print_gui_usage(void) {
    fputs(
        "FastControl GUI CLI\n"
        "\n"
        "Usage:\n"
        "  fastcontrol gui [global flags] <subcommand> [subcommand flags]\n"
        "\n"
        "Global Flags:\n"
        "  --target, --host <name|id>  Target host from saved servers or 'local'\n"
        "  --url <url>                 Explicit host base URL\n"
        "  --token-file <path>         Read auth bearer token from file\n"
        "  --pin <hex64>               Expected 64-char SPKI SHA-256 TLS pin\n"
        "  --insecure                  Skip HTTPS SPKI pin check (CLI only)\n"
        "  --timeout-ms <ms>           HTTP request timeout (default 15000)\n"
        "  --json                      Output machine-readable JSON\n"
        "  --quiet, -q                 Suppress summary output\n"
        "\n"
        "Subcommands:\n"
        "  targets                     List discovered local and paired hosts\n"
        "  status                      Show GUI engine status and permissions\n"
        "  displays                    List connected displays and virtual bounds\n"
        "  windows                     List onscreen windows and active modals\n"
        "  screenshot                  Capture 1-shot JPEG/PNG with optional overlays\n"
        "  ax                          Inspect normalized accessibility tree\n"
        "  ocr                         Run native OS OCR on window, display, or region\n"
        "  observe                     Single-RTT screenshot + AX tree + optional OCR + diff\n"
        "  click                       Click element ref, coordinates, or text match\n"
        "  type <text>                 Type or paste UTF-8 text\n"
        "  key <combo>                 Send key combo (e.g. primary+s, shift+tab)\n"
        "  scroll                      Scroll at ref or coordinates\n"
        "  drag                        Drag from x1,y1 to x2,y2\n"
        "  focus                       Focus window by --window or --app\n"
        "  wait                        Wait for settle, screen change, AX node, or OCR text\n"
        "  inspect                     Hit-test AX element at coordinates\n"
        "  clipboard <get|set <text>>  Read or set host clipboard text\n"
        "  batch --file <path|->       Execute compound JSON action steps\n",
        stdout
    );
    fflush(stdout);
}

/* =========================================================================
 * Subcommand Handlers
 * ========================================================================= */

static int cmd_targets(const CliGlobal *g) {
    FcGuiServerEntry entries[32];
    size_t count = fc_gui_client_discover_servers(NULL, g->port, entries, 32u);

    if (g->json) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (!doc) {
            return 1;
        }
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_bool(doc, root, "ok", true);
        yyjson_mut_val *arr = yyjson_mut_arr(doc);
        yyjson_mut_obj_add_val(doc, root, "targets", arr);

        for (size_t i = 0u; i < count; i++) {
            yyjson_mut_val *obj = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, obj, "id", entries[i].id);
            yyjson_mut_obj_add_str(doc, obj, "name", entries[i].name);
            yyjson_mut_obj_add_str(doc, obj, "url", entries[i].url);
            yyjson_mut_val *alts = yyjson_mut_arr(doc);
            for (size_t a = 0u; a < entries[i].alt_count; a++) {
                yyjson_mut_arr_add_str(doc, alts, entries[i].alts[a]);
            }
            yyjson_mut_obj_add_val(doc, obj, "alts", alts);
            yyjson_mut_obj_add_bool(doc, obj, "pinned", entries[i].pin[0] != '\0');
            yyjson_mut_obj_add_bool(doc, obj, "local", entries[i].is_local);
            yyjson_mut_obj_add_bool(doc, obj, "hasToken", entries[i].token[0] != '\0');
            yyjson_mut_arr_append(arr, obj);
        }

        size_t jlen = 0u;
        char *js = yyjson_mut_to_str(doc, &jlen);
        yyjson_mut_doc_free(doc);
        if (!js) {
            return 1;
        }
        print_raw_json_stdout((const uint8_t *)js, jlen);
        free(js);
        return 0;
    }

    if (!g->quiet) {
        for (size_t i = 0u; i < count; i++) {
            printf("%-18s %-24s %-34s %s%s\n",
                   entries[i].id[0] ? entries[i].id : "-",
                   entries[i].name[0] ? entries[i].name : "-",
                   entries[i].url,
                   entries[i].is_local ? "[local]" : "[remote]",
                   entries[i].pin[0] ? " [pinned]" : "");
        }
        fflush(stdout);
    }
    return 0;
}

static int cmd_simple_get(const CliGlobal *g, const char *endpoint, const char *kind) {
    FcGuiServerEntry target;
    if (!resolve_cli_target(g, &target)) {
        return 1;
    }
    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    int rc = perform_request(g, &target, "GET", endpoint, NULL, NULL, NULL, 0u, 0u, &resp);
    if (rc != 0) {
        if (resp.status != 0) {
            report_http_error(g, &resp);
        }
        fc_gui_http_resp_free(&resp);
        return rc;
    }

    if (g->json) {
        print_raw_json_stdout(resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return 0;
    }

    if (!g->quiet && resp.body && resp.body_len > 0u) {
        yyjson_doc *doc = yyjson_read((const char *)resp.body, resp.body_len, 0);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            if (strcmp(kind, "status") == 0) {
                const char *plat = yyjson_get_str(yyjson_obj_get(root, "platform"));
                const char *cspace = yyjson_get_str(yyjson_obj_get(root, "coordSpace"));
                bool avail = yyjson_get_bool(yyjson_obj_get(root, "available"));
                yyjson_val *perms = yyjson_obj_get(root, "permissions");
                bool p_scr = perms ? yyjson_get_bool(yyjson_obj_get(perms, "screenRecording")) : false;
                bool p_ax = perms ? yyjson_get_bool(yyjson_obj_get(perms, "accessibility")) : false;
                yyjson_val *cur = yyjson_obj_get(root, "cursor");
                double cx = cur ? yyjson_get_num(yyjson_obj_get(cur, "x")) : 0.0;
                double cy = cur ? yyjson_get_num(yyjson_obj_get(cur, "y")) : 0.0;
                uint64_t active_wid = yyjson_get_uint(yyjson_obj_get(root, "activeWindowId"));
                yyjson_val *modals = yyjson_obj_get(root, "modals");
                size_t mcount = (modals && yyjson_is_arr(modals)) ? yyjson_arr_size(modals) : 0u;
                printf("Target: %s (%s)\n", target.name, target.url);
                printf("Platform: %s (%s) Available: %s\n",
                       plat ? plat : "unknown",
                       cspace ? cspace : "unknown",
                       avail ? "yes" : "no");
                printf("Permissions: ScreenRecording=%s Accessibility=%s\n",
                       p_scr ? "yes" : "no",
                       p_ax ? "yes" : "no");
                printf("Cursor: (%.1f, %.1f) ActiveWindow: %llu Modals: %zu\n",
                       cx, cy, (unsigned long long)active_wid, mcount);
            } else if (strcmp(kind, "displays") == 0) {
                const char *cspace = yyjson_get_str(yyjson_obj_get(root, "coordSpace"));
                yyjson_val *vb = yyjson_obj_get(root, "virtualBounds");
                if (vb) {
                    printf("CoordSpace: %s VirtualBounds: (%.0f,%.0f %.0fx%.0f)\n",
                           cspace ? cspace : "host",
                           yyjson_get_num(yyjson_obj_get(vb, "x")),
                           yyjson_get_num(yyjson_obj_get(vb, "y")),
                           yyjson_get_num(yyjson_obj_get(vb, "w")),
                           yyjson_get_num(yyjson_obj_get(vb, "h")));
                }
                yyjson_val *arr = yyjson_obj_get(root, "displays");
                if (arr && yyjson_is_arr(arr)) {
                    size_t idx = 0u;
                    size_t max_i = 0u;
                    yyjson_val *d = NULL;
                    yyjson_arr_foreach(arr, idx, max_i, d) {
                        yyjson_val *b = yyjson_obj_get(d, "bounds");
                        const char *dname = yyjson_get_str(yyjson_obj_get(d, "name"));
                        printf("  [%llu] %s (%.0f,%.0f %.0fx%.0f) backing=%llux%llu scale=%.2f%s\n",
                               (unsigned long long)yyjson_get_uint(yyjson_obj_get(d, "displayId")),
                               dname ? dname : "Display",
                               b ? yyjson_get_num(yyjson_obj_get(b, "x")) : 0.0,
                               b ? yyjson_get_num(yyjson_obj_get(b, "y")) : 0.0,
                               b ? yyjson_get_num(yyjson_obj_get(b, "w")) : 0.0,
                               b ? yyjson_get_num(yyjson_obj_get(b, "h")) : 0.0,
                               (unsigned long long)yyjson_get_uint(yyjson_obj_get(d, "backingWidth")),
                               (unsigned long long)yyjson_get_uint(yyjson_obj_get(d, "backingHeight")),
                               yyjson_get_num(yyjson_obj_get(d, "dpiScale")),
                               yyjson_get_bool(yyjson_obj_get(d, "primary")) ? " [primary]" : "");
                    }
                }
            } else if (strcmp(kind, "windows") == 0) {
                yyjson_val *arr = yyjson_obj_get(root, "windows");
                if (arr && yyjson_is_arr(arr)) {
                    size_t idx = 0u;
                    size_t max_i = 0u;
                    yyjson_val *w = NULL;
                    yyjson_arr_foreach(arr, idx, max_i, w) {
                        yyjson_val *b = yyjson_obj_get(w, "bounds");
                        const char *app = yyjson_get_str(yyjson_obj_get(w, "appName"));
                        const char *title = yyjson_get_str(yyjson_obj_get(w, "title"));
                        bool foc = yyjson_get_bool(yyjson_obj_get(w, "focused"));
                        printf("%c [%llu] pid=%lld %s \"%s\" (%.0f,%.0f %.0fx%.0f)\n",
                               foc ? '*' : ' ',
                               (unsigned long long)yyjson_get_uint(yyjson_obj_get(w, "windowId")),
                               (long long)yyjson_get_sint(yyjson_obj_get(w, "pid")),
                               app ? app : "",
                               title ? title : "",
                               b ? yyjson_get_num(yyjson_obj_get(b, "x")) : 0.0,
                               b ? yyjson_get_num(yyjson_obj_get(b, "y")) : 0.0,
                               b ? yyjson_get_num(yyjson_obj_get(b, "w")) : 0.0,
                               b ? yyjson_get_num(yyjson_obj_get(b, "h")) : 0.0);
                    }
                }
            }
            yyjson_doc_free(doc);
            fflush(stdout);
        }
    }
    fc_gui_http_resp_free(&resp);
    return 0;
}

static int cmd_screenshot(const CliGlobal *g, int argc, char **argv) {
    const char *out_path = NULL;
    const char *format = NULL;
    uint32_t quality = 0u;
    uint32_t max_width = 0u;
    uint32_t max_height = 0u;
    uint32_t window_id = 0u;
    const char *display_id = NULL;
    const char *region = NULL;
    const char *zoom_ref = NULL;
    const char *snapshot_id = NULL;
    uint32_t pad = 0u;
    bool has_pad = false;
    bool grid = false;
    uint32_t grid_step = 0u;
    const char *grid_space = NULL;
    bool som = false;
    bool cursor = false;
    bool if_changed = false;
    const char *since_hash = NULL;
    uint32_t dhash_threshold = 0u;
    bool has_dhash_threshold = false;

    for (int i = 1; i < argc; i++) {
        const char *val = NULL;
        if (is_opt_name(argv[i], "--out") || is_opt_name(argv[i], "-o")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "-o") ? "-o" : "--out", &val)) return 2;
            out_path = val;
        } else if (is_opt_name(argv[i], "--format")) {
            if (!match_opt_val(argc, argv, &i, "--format", &val)) return 2;
            format = val;
        } else if (is_opt_name(argv[i], "--quality")) {
            if (!match_opt_val(argc, argv, &i, "--quality", &val) || !parse_u32_str(val, &quality)) {
                fprintf(stderr, "Invalid --quality\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--max-width")) {
            if (!match_opt_val(argc, argv, &i, "--max-width", &val) || !parse_u32_str(val, &max_width)) {
                fprintf(stderr, "Invalid --max-width\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--max-height")) {
            if (!match_opt_val(argc, argv, &i, "--max-height", &val) || !parse_u32_str(val, &max_height)) {
                fprintf(stderr, "Invalid --max-height\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--window")) {
            if (!match_opt_val(argc, argv, &i, "--window", &val) || !parse_u32_str(val, &window_id)) {
                fprintf(stderr, "Invalid --window\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--display")) {
            if (!match_opt_val(argc, argv, &i, "--display", &val)) return 2;
            display_id = val;
        } else if (is_opt_name(argv[i], "--region")) {
            if (!match_opt_val(argc, argv, &i, "--region", &val)) return 2;
            double rx = 0.0, ry = 0.0, rw = 0.0, rh = 0.0;
            if (!parse_rect_quad(val, &rx, &ry, &rw, &rh)) {
                fprintf(stderr, "Invalid --region (expected x,y,w,h)\n");
                return 2;
            }
            region = val;
        } else if (is_opt_name(argv[i], "--zoom-ref")) {
            if (!match_opt_val(argc, argv, &i, "--zoom-ref", &val)) return 2;
            zoom_ref = val;
        } else if (is_opt_name(argv[i], "--snapshot")) {
            if (!match_opt_val(argc, argv, &i, "--snapshot", &val)) return 2;
            snapshot_id = val;
        } else if (is_opt_name(argv[i], "--pad")) {
            if (!match_opt_val(argc, argv, &i, "--pad", &val) || !parse_u32_str(val, &pad)) {
                fprintf(stderr, "Invalid --pad\n");
                return 2;
            }
            has_pad = true;
        } else if (strcmp(argv[i], "--grid") == 0) {
            grid = true;
        } else if (is_opt_name(argv[i], "--grid-step")) {
            if (!match_opt_val(argc, argv, &i, "--grid-step", &val) || !parse_u32_str(val, &grid_step)) {
                fprintf(stderr, "Invalid --grid-step\n");
                return 2;
            }
            grid = true;
        } else if (is_opt_name(argv[i], "--grid-space")) {
            if (!match_opt_val(argc, argv, &i, "--grid-space", &val)) return 2;
            grid_space = val;
            grid = true;
        } else if (strcmp(argv[i], "--som") == 0) {
            som = true;
        } else if (strcmp(argv[i], "--cursor") == 0) {
            cursor = true;
        } else if (is_opt_name(argv[i], "--if-changed")) {
            if_changed = true;
            if (strncmp(argv[i], "--if-changed=", 13u) == 0) {
                since_hash = argv[i] + 13u;
            } else if (i + 1 < argc && argv[i + 1][0] != '-') {
                since_hash = argv[++i];
            }
        } else if (is_opt_name(argv[i], "--since-hash")) {
            if (!match_opt_val(argc, argv, &i, "--since-hash", &val)) return 2;
            since_hash = val;
            if_changed = true;
        } else if (is_opt_name(argv[i], "--dhash-threshold")) {
            if (!match_opt_val(argc, argv, &i, "--dhash-threshold", &val) || !parse_u32_str(val, &dhash_threshold)) {
                fprintf(stderr, "Invalid --dhash-threshold\n");
                return 2;
            }
            has_dhash_threshold = true;
        } else {
            fprintf(stderr, "Unknown screenshot option: %s\n", argv[i]);
            return 2;
        }
    }

    StrBuf path;
    strbuf_init(&path);
    bool qok = strbuf_append_str(&path, "/api/gui/screenshot");
    if (qok && format) qok = query_append_kv(&path, "format", format);
    if (qok && quality > 0u) qok = query_append_u32(&path, "quality", quality);
    if (qok && max_width > 0u) qok = query_append_u32(&path, "maxWidth", max_width);
    if (qok && max_height > 0u) qok = query_append_u32(&path, "maxHeight", max_height);
    if (qok && window_id > 0u) qok = query_append_u32(&path, "windowId", window_id);
    if (qok && display_id) qok = query_append_kv(&path, "displayId", display_id);
    if (qok && region) qok = query_append_kv(&path, "region", region);
    if (qok && zoom_ref) qok = query_append_kv(&path, "zoomRef", zoom_ref);
    if (qok && snapshot_id) qok = query_append_kv(&path, "snapshotId", snapshot_id);
    if (qok && has_pad) qok = query_append_u32(&path, "pad", pad);
    if (qok && grid) qok = query_append_kv(&path, "grid", "1");
    if (qok && grid_step > 0u) qok = query_append_u32(&path, "gridStep", grid_step);
    if (qok && grid_space) qok = query_append_kv(&path, "gridSpace", grid_space);
    if (qok && som) qok = query_append_kv(&path, "som", "1");
    if (qok && cursor) qok = query_append_kv(&path, "cursor", "1");
    if (qok && if_changed) qok = query_append_kv(&path, "ifChanged", "1");
    if (qok && since_hash && since_hash[0] != '\0') qok = query_append_kv(&path, "sinceHash", since_hash);
    if (qok && has_dhash_threshold) qok = query_append_u32(&path, "dhashThreshold", dhash_threshold);
    if (!qok) {
        strbuf_free(&path);
        return 1;
    }

    char if_none_match[96];
    if_none_match[0] = '\0';
    if (since_hash && since_hash[0] != '\0') {
        if (since_hash[0] == '"') {
            (void)snprintf(if_none_match, sizeof(if_none_match), "%s", since_hash);
        } else {
            (void)snprintf(if_none_match, sizeof(if_none_match), "\"%s\"", since_hash);
        }
    }

    FcGuiServerEntry target;
    if (!resolve_cli_target(g, &target)) {
        strbuf_free(&path);
        return 1;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    int rc = perform_request(g, &target, "GET", path.data, NULL,
                             if_none_match[0] ? if_none_match : NULL,
                             NULL, 0u, 0u, &resp);
    strbuf_free(&path);

    if (resp.status == 304) {
        if (g->json) {
            yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
            if (doc) {
                yyjson_mut_val *r = yyjson_mut_obj(doc);
                yyjson_mut_doc_set_root(doc, r);
                yyjson_mut_obj_add_bool(doc, r, "ok", true);
                yyjson_mut_obj_add_bool(doc, r, "unchanged", true);
                yyjson_mut_obj_add_str(doc, r, "etag", resp.etag);
                yyjson_mut_obj_add_str(doc, r, "frameHash", resp.header_frame_hash);
                yyjson_mut_obj_add_str(doc, r, "dhash", resp.header_dhash);
                yyjson_mut_obj_add_real(doc, r, "changedPct", resp.header_changed_pct);
                size_t jlen = 0u;
                char *js = yyjson_mut_to_str(doc, &jlen);
                yyjson_mut_doc_free(doc);
                if (js) {
                    print_raw_json_stdout((const uint8_t *)js, jlen);
                    free(js);
                }
            }
        } else if (!g->quiet) {
            printf("Unchanged (304 Not Modified) hash=%s dhash=%s\n",
                   resp.header_frame_hash, resp.header_dhash);
            fflush(stdout);
        }
        fc_gui_http_resp_free(&resp);
        return 3;
    }

    if (rc != 0) {
        if (resp.status != 0) {
            report_http_error(g, &resp);
        }
        fc_gui_http_resp_free(&resp);
        return rc;
    }

    bool wrote_stdout_binary = false;
    if (out_path) {
        if (!cli_write_binary_out(out_path, resp.body, resp.body_len)) {
            fprintf(stderr, "Failed to write screenshot to %s\n", out_path);
            fc_gui_http_resp_free(&resp);
            return 1;
        }
        if (strcmp(out_path, "-") == 0) {
            wrote_stdout_binary = true;
        }
    } else if (!g->json && !isatty(STDOUT_FILENO)) {
        if (!cli_write_binary_out("-", resp.body, resp.body_len)) {
            fc_gui_http_resp_free(&resp);
            return 1;
        }
        wrote_stdout_binary = true;
    }

    if (!wrote_stdout_binary) {
        if (g->json) {
            yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
            if (doc) {
                yyjson_mut_val *r = yyjson_mut_obj(doc);
                yyjson_mut_doc_set_root(doc, r);
                yyjson_mut_obj_add_bool(doc, r, "ok", true);
                yyjson_mut_obj_add_str(doc, r, "mimeType", resp.content_type);
                yyjson_mut_obj_add_uint(doc, r, "bytes", (uint64_t)resp.body_len);
                if (out_path) {
                    yyjson_mut_obj_add_str(doc, r, "path", out_path);
                }
                yyjson_mut_obj_add_str(doc, r, "etag", resp.etag);
                yyjson_mut_obj_add_str(doc, r, "snapshotId", resp.header_snapshot_id);
                yyjson_mut_obj_add_str(doc, r, "frameHash", resp.header_frame_hash);
                yyjson_mut_obj_add_str(doc, r, "dhash", resp.header_dhash);
                yyjson_mut_obj_add_real(doc, r, "changedPct", resp.header_changed_pct);
                yyjson_mut_val *tr = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_real(doc, tr, "originX", resp.header_transform.origin_x);
                yyjson_mut_obj_add_real(doc, tr, "originY", resp.header_transform.origin_y);
                yyjson_mut_obj_add_real(doc, tr, "sourceW", resp.header_transform.source_w);
                yyjson_mut_obj_add_real(doc, tr, "sourceH", resp.header_transform.source_h);
                yyjson_mut_obj_add_uint(doc, tr, "imageW", resp.header_transform.image_w);
                yyjson_mut_obj_add_uint(doc, tr, "imageH", resp.header_transform.image_h);
                yyjson_mut_obj_add_real(doc, tr, "dpiScale", resp.header_transform.dpi_scale);
                yyjson_mut_obj_add_uint(doc, tr, "windowId", resp.header_transform.window_id);
                yyjson_mut_obj_add_uint(doc, tr, "displayId", resp.header_transform.display_id);
                yyjson_mut_obj_add_val(doc, r, "transform", tr);
                size_t jlen = 0u;
                char *js = yyjson_mut_to_str(doc, &jlen);
                yyjson_mut_doc_free(doc);
                if (js) {
                    print_raw_json_stdout((const uint8_t *)js, jlen);
                    free(js);
                }
            }
        } else if (!g->quiet) {
            printf("Screenshot %ux%u (%zu bytes, %s) snapshot=%s hash=%s dhash=%s%s%s\n",
                   resp.header_transform.image_w,
                   resp.header_transform.image_h,
                   resp.body_len,
                   resp.content_type[0] ? resp.content_type : "image",
                   resp.header_snapshot_id[0] ? resp.header_snapshot_id : "-",
                   resp.header_frame_hash[0] ? resp.header_frame_hash : "-",
                   resp.header_dhash[0] ? resp.header_dhash : "-",
                   out_path ? " saved=" : "",
                   out_path ? out_path : "");
            fflush(stdout);
        }
    }

    fc_gui_http_resp_free(&resp);
    return 0;
}

static int cmd_ax(const CliGlobal *g, int argc, char **argv) {
    uint32_t window_id = 0u;
    int32_t pid = 0;
    const char *mode = NULL;
    uint32_t depth = 0u;
    uint32_t max_nodes = 0u;
    uint32_t budget_ms = 0u;
    const char *query = NULL;
    const char *role = NULL;
    const char *identifier = NULL;
    const char *format = NULL;
    bool no_web_ax = false;
    bool include_offscreen = false;

    for (int i = 1; i < argc; i++) {
        const char *val = NULL;
        if (is_opt_name(argv[i], "--window")) {
            if (!match_opt_val(argc, argv, &i, "--window", &val) || !parse_u32_str(val, &window_id)) {
                fprintf(stderr, "Invalid --window\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--pid")) {
            if (!match_opt_val(argc, argv, &i, "--pid", &val) || !parse_i32_str(val, &pid)) {
                fprintf(stderr, "Invalid --pid\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--mode")) {
            if (!match_opt_val(argc, argv, &i, "--mode", &val)) return 2;
            mode = val;
        } else if (is_opt_name(argv[i], "--depth")) {
            if (!match_opt_val(argc, argv, &i, "--depth", &val) || !parse_u32_str(val, &depth)) {
                fprintf(stderr, "Invalid --depth\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--max-nodes")) {
            if (!match_opt_val(argc, argv, &i, "--max-nodes", &val) || !parse_u32_str(val, &max_nodes)) {
                fprintf(stderr, "Invalid --max-nodes\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--budget-ms")) {
            if (!match_opt_val(argc, argv, &i, "--budget-ms", &val) || !parse_u32_str(val, &budget_ms)) {
                fprintf(stderr, "Invalid --budget-ms\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--query")) {
            if (!match_opt_val(argc, argv, &i, "--query", &val)) return 2;
            query = val;
        } else if (is_opt_name(argv[i], "--role")) {
            if (!match_opt_val(argc, argv, &i, "--role", &val)) return 2;
            role = val;
        } else if (is_opt_name(argv[i], "--identifier")) {
            if (!match_opt_val(argc, argv, &i, "--identifier", &val)) return 2;
            identifier = val;
        } else if (is_opt_name(argv[i], "--format")) {
            if (!match_opt_val(argc, argv, &i, "--format", &val)) return 2;
            format = val;
        } else if (strcmp(argv[i], "--no-web-ax") == 0) {
            no_web_ax = true;
        } else if (strcmp(argv[i], "--include-offscreen") == 0) {
            include_offscreen = true;
        } else {
            fprintf(stderr, "Unknown ax option: %s\n", argv[i]);
            return 2;
        }
    }

    if (!format) {
        format = g->json ? "json" : "compact";
    }

    StrBuf path;
    strbuf_init(&path);
    bool qok = strbuf_append_str(&path, "/api/gui/ax");
    if (qok && window_id > 0u) qok = query_append_u32(&path, "windowId", window_id);
    if (qok && pid > 0) qok = query_append_u32(&path, "pid", (uint32_t)pid);
    if (qok && mode) qok = query_append_kv(&path, "mode", mode);
    if (qok && depth > 0u) qok = query_append_u32(&path, "depth", depth);
    if (qok && max_nodes > 0u) qok = query_append_u32(&path, "maxNodes", max_nodes);
    if (qok && budget_ms > 0u) qok = query_append_u32(&path, "budgetMs", budget_ms);
    if (qok && query) qok = query_append_kv(&path, "query", query);
    if (qok && role) qok = query_append_kv(&path, "role", role);
    if (qok && identifier) qok = query_append_kv(&path, "identifier", identifier);
    if (qok && format) qok = query_append_kv(&path, "format", format);
    if (qok && no_web_ax) qok = query_append_kv(&path, "activateWebAx", "0");
    if (qok && include_offscreen) qok = query_append_kv(&path, "includeOffscreen", "1");
    if (!qok) {
        strbuf_free(&path);
        return 1;
    }

    FcGuiServerEntry target;
    if (!resolve_cli_target(g, &target)) {
        strbuf_free(&path);
        return 1;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    int rc = perform_request(g, &target, "GET", path.data, NULL, NULL, NULL, 0u, 0u, &resp);
    strbuf_free(&path);
    if (rc != 0) {
        if (resp.status != 0) {
            report_http_error(g, &resp);
        }
        fc_gui_http_resp_free(&resp);
        return rc;
    }

    if (g->json || strcmp(format, "json") == 0) {
        print_raw_json_stdout(resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return 0;
    }

    if (!g->quiet && resp.body && resp.body_len > 0u) {
        yyjson_doc *doc = yyjson_read((const char *)resp.body, resp.body_len, 0);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            const char *sid = yyjson_get_str(yyjson_obj_get(root, "snapshotId"));
            const char *app = yyjson_get_str(yyjson_obj_get(root, "appName"));
            const char *title = yyjson_get_str(yyjson_obj_get(root, "windowTitle"));
            uint64_t wid = yyjson_get_uint(yyjson_obj_get(root, "windowId"));
            const char *compact = yyjson_get_str(yyjson_obj_get(root, "compactText"));
            printf("Snapshot: %s Window: %llu %s \"%s\"\n",
                   sid ? sid : "-",
                   (unsigned long long)wid,
                   app ? app : "",
                   title ? title : "");
            if (compact && compact[0] != '\0') {
                fputs(compact, stdout);
                if (compact[strlen(compact) - 1u] != '\n') {
                    fputc('\n', stdout);
                }
            }
            yyjson_doc_free(doc);
            fflush(stdout);
        }
    }
    fc_gui_http_resp_free(&resp);
    return 0;
}

static void print_ocr_lines_human(yyjson_val *ocr_obj) {
    if (!ocr_obj || !yyjson_is_obj(ocr_obj)) {
        return;
    }
    const char *engine = yyjson_get_str(yyjson_obj_get(ocr_obj, "engine"));
    uint64_t elapsed = yyjson_get_uint(yyjson_obj_get(ocr_obj, "elapsedMs"));
    uint64_t count = yyjson_get_uint(yyjson_obj_get(ocr_obj, "count"));
    yyjson_val *lines = yyjson_obj_get(ocr_obj, "lines");
    if (count == 0u && lines && yyjson_is_arr(lines)) {
        count = (uint64_t)yyjson_arr_size(lines);
    }
    printf("OCR: engine=%s elapsed=%llums count=%llu\n",
           (engine && engine[0]) ? engine : "unknown",
           (unsigned long long)elapsed,
           (unsigned long long)count);
    if (lines && yyjson_is_arr(lines)) {
        size_t idx = 0u;
        size_t max_i = 0u;
        yyjson_val *ln = NULL;
        yyjson_arr_foreach(lines, idx, max_i, ln) {
            uint64_t lid = yyjson_get_uint(yyjson_obj_get(ln, "id"));
            const char *txt = yyjson_get_str(yyjson_obj_get(ln, "text"));
            double conf = yyjson_get_num(yyjson_obj_get(ln, "confidence"));
            yyjson_val *b = yyjson_obj_get(ln, "bounds");
            printf("  [%llu] \"%s\" (%.0f,%.0f %.0fx%.0f) conf=%.2f\n",
                   (unsigned long long)(lid > 0u ? lid : (uint64_t)(idx + 1u)),
                   txt ? txt : "",
                   b ? yyjson_get_num(yyjson_obj_get(b, "x")) : 0.0,
                   b ? yyjson_get_num(yyjson_obj_get(b, "y")) : 0.0,
                   b ? yyjson_get_num(yyjson_obj_get(b, "w")) : 0.0,
                   b ? yyjson_get_num(yyjson_obj_get(b, "h")) : 0.0,
                   conf);
        }
    }
}

static int cmd_ocr(const CliGlobal *g, int argc, char **argv) {
    uint32_t window_id = 0u;
    const char *display_id = NULL;
    const char *region = NULL;
    bool accurate = false;
    const char *lang = NULL;
    const char *query = NULL;

    for (int i = 1; i < argc; i++) {
        const char *val = NULL;
        if (is_opt_name(argv[i], "--window")) {
            if (!match_opt_val(argc, argv, &i, "--window", &val) || !parse_u32_str(val, &window_id)) {
                fprintf(stderr, "Invalid --window\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--display")) {
            if (!match_opt_val(argc, argv, &i, "--display", &val)) return 2;
            display_id = val;
        } else if (is_opt_name(argv[i], "--region")) {
            if (!match_opt_val(argc, argv, &i, "--region", &val)) return 2;
            double rx = 0.0, ry = 0.0, rw = 0.0, rh = 0.0;
            if (!parse_rect_quad(val, &rx, &ry, &rw, &rh)) {
                fprintf(stderr, "Invalid --region (expected x,y,w,h)\n");
                return 2;
            }
            region = val;
        } else if (strcmp(argv[i], "--accurate") == 0) {
            accurate = true;
        } else if (is_opt_name(argv[i], "--lang")) {
            if (!match_opt_val(argc, argv, &i, "--lang", &val)) return 2;
            lang = val;
        } else if (is_opt_name(argv[i], "--query")) {
            if (!match_opt_val(argc, argv, &i, "--query", &val)) return 2;
            query = val;
        } else {
            fprintf(stderr, "Unknown ocr option: %s\n", argv[i]);
            return 2;
        }
    }

    StrBuf path;
    strbuf_init(&path);
    bool qok = strbuf_append_str(&path, "/api/gui/ocr");
    if (qok && window_id > 0u) qok = query_append_u32(&path, "windowId", window_id);
    if (qok && display_id) qok = query_append_kv(&path, "displayId", display_id);
    if (qok && region) qok = query_append_kv(&path, "region", region);
    if (qok && accurate) qok = query_append_kv(&path, "accurate", "1");
    if (qok && lang) qok = query_append_kv(&path, "lang", lang);
    if (qok && query) qok = query_append_kv(&path, "query", query);
    if (!qok) {
        strbuf_free(&path);
        return 1;
    }

    FcGuiServerEntry target;
    if (!resolve_cli_target(g, &target)) {
        strbuf_free(&path);
        return 1;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    int rc = perform_request(g, &target, "GET", path.data, NULL, NULL, NULL, 0u, 0u, &resp);
    strbuf_free(&path);
    if (rc != 0) {
        if (resp.status != 0) {
            report_http_error(g, &resp);
        }
        fc_gui_http_resp_free(&resp);
        return rc;
    }

    if (g->json) {
        print_raw_json_stdout(resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return 0;
    }

    if (!g->quiet && resp.body && resp.body_len > 0u) {
        yyjson_doc *doc = yyjson_read((const char *)resp.body, resp.body_len, 0);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *ocr_obj = yyjson_obj_get(root, "ocr");
            print_ocr_lines_human(ocr_obj ? ocr_obj : root);
            yyjson_doc_free(doc);
            fflush(stdout);
        }
    }
    fc_gui_http_resp_free(&resp);
    return 0;
}

static int cmd_observe(const CliGlobal *g, int argc, char **argv) {
    const char *out_path = NULL;
    uint32_t window_id = 0u;
    const char *display_id = NULL;
    bool has_region = false;
    double rx = 0.0, ry = 0.0, rw = 0.0, rh = 0.0;
    bool include_screenshot = true;
    bool include_ax = true;
    const char *ax_mode = NULL;
    const char *ax_format = NULL;
    uint32_t depth = 0u;
    uint32_t max_nodes = 0u;
    const char *format = NULL;
    uint32_t quality = 0u;
    uint32_t max_width = 0u;
    uint32_t max_height = 0u;
    bool grid = false;
    uint32_t grid_step = 0u;
    const char *grid_space = NULL;
    bool som = false;
    bool has_som = false;
    bool cursor = false;
    bool has_cursor = false;
    const char *since_hash = NULL;
    bool skip_if_unchanged = false;
    uint32_t dhash_threshold = 0u;
    bool has_dhash_threshold = false;
    bool include_ocr = false;
    bool ocr_fallback = false;
    bool ocr_accurate = false;
    const char *ocr_lang = NULL;

    for (int i = 1; i < argc; i++) {
        const char *val = NULL;
        if (is_opt_name(argv[i], "--out") || is_opt_name(argv[i], "-o")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "-o") ? "-o" : "--out", &val)) return 2;
            out_path = val;
        } else if (is_opt_name(argv[i], "--window")) {
            if (!match_opt_val(argc, argv, &i, "--window", &val) || !parse_u32_str(val, &window_id)) {
                fprintf(stderr, "Invalid --window\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--display")) {
            if (!match_opt_val(argc, argv, &i, "--display", &val)) return 2;
            display_id = val;
        } else if (is_opt_name(argv[i], "--region")) {
            if (!match_opt_val(argc, argv, &i, "--region", &val) || !parse_rect_quad(val, &rx, &ry, &rw, &rh)) {
                fprintf(stderr, "Invalid --region (expected x,y,w,h)\n");
                return 2;
            }
            has_region = true;
        } else if (strcmp(argv[i], "--no-screenshot") == 0) {
            include_screenshot = false;
        } else if (strcmp(argv[i], "--no-ax") == 0) {
            include_ax = false;
        } else if (is_opt_name(argv[i], "--ax-mode") || is_opt_name(argv[i], "--mode")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "--mode") ? "--mode" : "--ax-mode", &val)) return 2;
            ax_mode = val;
        } else if (is_opt_name(argv[i], "--ax-format")) {
            if (!match_opt_val(argc, argv, &i, "--ax-format", &val)) return 2;
            ax_format = val;
        } else if (is_opt_name(argv[i], "--depth")) {
            if (!match_opt_val(argc, argv, &i, "--depth", &val) || !parse_u32_str(val, &depth)) {
                fprintf(stderr, "Invalid --depth\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--max-nodes")) {
            if (!match_opt_val(argc, argv, &i, "--max-nodes", &val) || !parse_u32_str(val, &max_nodes)) {
                fprintf(stderr, "Invalid --max-nodes\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--format")) {
            if (!match_opt_val(argc, argv, &i, "--format", &val)) return 2;
            format = val;
        } else if (is_opt_name(argv[i], "--quality")) {
            if (!match_opt_val(argc, argv, &i, "--quality", &val) || !parse_u32_str(val, &quality)) {
                fprintf(stderr, "Invalid --quality\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--max-width")) {
            if (!match_opt_val(argc, argv, &i, "--max-width", &val) || !parse_u32_str(val, &max_width)) {
                fprintf(stderr, "Invalid --max-width\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--max-height")) {
            if (!match_opt_val(argc, argv, &i, "--max-height", &val) || !parse_u32_str(val, &max_height)) {
                fprintf(stderr, "Invalid --max-height\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--grid") == 0) {
            grid = true;
        } else if (is_opt_name(argv[i], "--grid-step")) {
            if (!match_opt_val(argc, argv, &i, "--grid-step", &val) || !parse_u32_str(val, &grid_step)) {
                fprintf(stderr, "Invalid --grid-step\n");
                return 2;
            }
            grid = true;
        } else if (is_opt_name(argv[i], "--grid-space")) {
            if (!match_opt_val(argc, argv, &i, "--grid-space", &val)) return 2;
            grid_space = val;
            grid = true;
        } else if (strcmp(argv[i], "--som") == 0) {
            som = true;
            has_som = true;
        } else if (strcmp(argv[i], "--no-som") == 0) {
            som = false;
            has_som = true;
        } else if (strcmp(argv[i], "--cursor") == 0) {
            cursor = true;
            has_cursor = true;
        } else if (strcmp(argv[i], "--no-cursor") == 0) {
            cursor = false;
            has_cursor = true;
        } else if (is_opt_name(argv[i], "--if-changed")) {
            skip_if_unchanged = true;
            if (strncmp(argv[i], "--if-changed=", 13u) == 0) {
                since_hash = argv[i] + 13u;
            } else if (i + 1 < argc && argv[i + 1][0] != '-') {
                since_hash = argv[++i];
            }
        } else if (is_opt_name(argv[i], "--since-hash")) {
            if (!match_opt_val(argc, argv, &i, "--since-hash", &val)) return 2;
            since_hash = val;
        } else if (strcmp(argv[i], "--skip-image-if-unchanged") == 0) {
            skip_if_unchanged = true;
        } else if (is_opt_name(argv[i], "--dhash-threshold")) {
            if (!match_opt_val(argc, argv, &i, "--dhash-threshold", &val) || !parse_u32_str(val, &dhash_threshold)) {
                fprintf(stderr, "Invalid --dhash-threshold\n");
                return 2;
            }
            has_dhash_threshold = true;
        } else if (strcmp(argv[i], "--ocr") == 0) {
            include_ocr = true;
        } else if (strcmp(argv[i], "--ocr-fallback") == 0) {
            ocr_fallback = true;
        } else if (strcmp(argv[i], "--ocr-accurate") == 0) {
            ocr_accurate = true;
        } else if (is_opt_name(argv[i], "--lang") || is_opt_name(argv[i], "--ocr-lang")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "--lang") ? "--lang" : "--ocr-lang", &val)) return 2;
            ocr_lang = val;
        } else {
            fprintf(stderr, "Unknown observe option: %s\n", argv[i]);
            return 2;
        }
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return 1;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    if (window_id > 0u) yyjson_mut_obj_add_uint(doc, root, "windowId", window_id);
    if (display_id) yyjson_mut_obj_add_str(doc, root, "displayId", display_id);
    if (has_region) {
        yyjson_mut_val *reg = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_real(doc, reg, "x", rx);
        yyjson_mut_obj_add_real(doc, reg, "y", ry);
        yyjson_mut_obj_add_real(doc, reg, "w", rw);
        yyjson_mut_obj_add_real(doc, reg, "h", rh);
        yyjson_mut_obj_add_val(doc, root, "region", reg);
    }
    yyjson_mut_obj_add_bool(doc, root, "includeScreenshot", include_screenshot);
    yyjson_mut_obj_add_bool(doc, root, "includeAx", include_ax);
    if (ax_mode) yyjson_mut_obj_add_str(doc, root, "axMode", ax_mode);
    yyjson_mut_obj_add_str(doc, root, "axFormat", ax_format ? ax_format : "compact");
    if (depth > 0u) yyjson_mut_obj_add_uint(doc, root, "maxDepth", depth);
    if (max_nodes > 0u) yyjson_mut_obj_add_uint(doc, root, "maxNodes", max_nodes);
    if (format) yyjson_mut_obj_add_str(doc, root, "format", format);
    if (quality > 0u) yyjson_mut_obj_add_uint(doc, root, "quality", quality);
    if (max_width > 0u) yyjson_mut_obj_add_uint(doc, root, "maxWidth", max_width);
    if (max_height > 0u) yyjson_mut_obj_add_uint(doc, root, "maxHeight", max_height);
    if (grid) yyjson_mut_obj_add_bool(doc, root, "grid", true);
    if (grid_step > 0u) yyjson_mut_obj_add_uint(doc, root, "gridStep", grid_step);
    if (grid_space) yyjson_mut_obj_add_str(doc, root, "gridSpace", grid_space);
    if (has_som) yyjson_mut_obj_add_bool(doc, root, "som", som);
    if (has_cursor) yyjson_mut_obj_add_bool(doc, root, "cursor", cursor);
    if (since_hash && since_hash[0] != '\0') yyjson_mut_obj_add_str(doc, root, "sinceHash", since_hash);
    if (skip_if_unchanged) yyjson_mut_obj_add_bool(doc, root, "skipImageIfUnchanged", true);
    if (has_dhash_threshold) yyjson_mut_obj_add_uint(doc, root, "dhashThreshold", dhash_threshold);
    if (include_ocr) yyjson_mut_obj_add_bool(doc, root, "includeOcr", true);
    if (ocr_fallback) yyjson_mut_obj_add_bool(doc, root, "ocrFallback", true);
    if (ocr_accurate) yyjson_mut_obj_add_bool(doc, root, "ocrAccurate", true);
    if (ocr_lang) yyjson_mut_obj_add_str(doc, root, "ocrLang", ocr_lang);

    size_t req_len = 0u;
    char *req_json = yyjson_mut_to_str(doc, &req_len);
    yyjson_mut_doc_free(doc);
    if (!req_json) {
        return 1;
    }

    FcGuiServerEntry target;
    if (!resolve_cli_target(g, &target)) {
        free(req_json);
        return 1;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    int rc = perform_request(g, &target, "POST", "/api/gui/observe", "application/json",
                             NULL, (const uint8_t *)req_json, req_len, 0u, &resp);
    free(req_json);
    if (rc != 0) {
        if (resp.status != 0) {
            report_http_error(g, &resp);
        }
        fc_gui_http_resp_free(&resp);
        return rc;
    }

    yyjson_doc *rdoc = (resp.body && resp.body_len > 0u)
        ? yyjson_read((const char *)resp.body, resp.body_len, 0)
        : NULL;
    if (out_path && rdoc) {
        if (!save_base64_image_from_json(yyjson_doc_get_root(rdoc), out_path, false)) {
            yyjson_doc_free(rdoc);
            fc_gui_http_resp_free(&resp);
            return 1;
        }
    }

    if (g->json) {
        print_raw_json_stdout(resp.body, resp.body_len);
    } else if (!g->quiet && rdoc) {
        yyjson_val *r = yyjson_doc_get_root(rdoc);
        const char *sid = yyjson_get_str(yyjson_obj_get(r, "snapshotId"));
        const char *fhash = yyjson_get_str(yyjson_obj_get(r, "frameHash"));
        const char *dh = yyjson_get_str(yyjson_obj_get(r, "dhash"));
        yyjson_val *aw = yyjson_obj_get(r, "activeWindow");
        const char *app = aw ? yyjson_get_str(yyjson_obj_get(aw, "appName")) : NULL;
        const char *title = aw ? yyjson_get_str(yyjson_obj_get(aw, "title")) : NULL;
        printf("Snapshot: %s Hash: %s DHash: %s Window: %s \"%s\"%s%s\n",
               sid ? sid : "-",
               fhash ? fhash : "-",
               dh ? dh : "-",
               app ? app : "",
               title ? title : "",
               out_path ? " Saved: " : "",
               out_path ? out_path : "");
        yyjson_val *ax = yyjson_obj_get(r, "ax");
        const char *compact = ax ? yyjson_get_str(yyjson_obj_get(ax, "compactText")) : NULL;
        if (compact && compact[0] != '\0') {
            fputs(compact, stdout);
            if (compact[strlen(compact) - 1u] != '\n') {
                fputc('\n', stdout);
            }
        }
        yyjson_val *ocr_obj = yyjson_obj_get(r, "ocr");
        if (ocr_obj && yyjson_is_obj(ocr_obj)) {
            print_ocr_lines_human(ocr_obj);
        }
        fflush(stdout);
    }

    if (rdoc) {
        yyjson_doc_free(rdoc);
    }
    fc_gui_http_resp_free(&resp);
    return 0;
}

typedef struct CliPostActOpts {
    const char *focus_policy;
    bool ignore_modal;
    uint32_t settle_ms;
    uint32_t wait_timeout_ms;
    const char *ocr_appear;
    bool return_ax;
    bool return_screenshot;
    bool som;
    bool grid;
    const char *out_path;
} CliPostActOpts;

static bool parse_common_act_opt(int argc, char **argv, int *i, CliPostActOpts *o, bool *handled) {
    *handled = true;
    const char *val = NULL;
    if (is_opt_name(argv[*i], "--focus-policy")) {
        if (!match_opt_val(argc, argv, i, "--focus-policy", &val)) return false;
        o->focus_policy = val;
        return true;
    }
    if (strcmp(argv[*i], "--ignore-modal") == 0) {
        o->ignore_modal = true;
        return true;
    }
    if (is_opt_name(argv[*i], "--settle")) {
        if (!match_opt_val(argc, argv, i, "--settle", &val) || !parse_u32_str(val, &o->settle_ms)) {
            fprintf(stderr, "Invalid --settle\n");
            return false;
        }
        return true;
    }
    if (is_opt_name(argv[*i], "--wait-timeout")) {
        if (!match_opt_val(argc, argv, i, "--wait-timeout", &val) || !parse_u32_str(val, &o->wait_timeout_ms)) {
            fprintf(stderr, "Invalid --wait-timeout\n");
            return false;
        }
        return true;
    }
    if (is_opt_name(argv[*i], "--ocr-appear")) {
        if (!match_opt_val(argc, argv, i, "--ocr-appear", &val)) return false;
        o->ocr_appear = val;
        return true;
    }
    if (strcmp(argv[*i], "--return-ax") == 0) {
        o->return_ax = true;
        return true;
    }
    if (strcmp(argv[*i], "--return-screenshot") == 0) {
        o->return_screenshot = true;
        return true;
    }
    if (strcmp(argv[*i], "--som") == 0) {
        o->som = true;
        return true;
    }
    if (strcmp(argv[*i], "--grid") == 0) {
        o->grid = true;
        return true;
    }
    if (is_opt_name(argv[*i], "--out") || is_opt_name(argv[*i], "-o")) {
        if (!match_opt_val(argc, argv, i, is_opt_name(argv[*i], "-o") ? "-o" : "--out", &val)) return false;
        o->out_path = val;
        o->return_screenshot = true;
        return true;
    }
    *handled = false;
    return true;
}

static void append_modifiers_csv(yyjson_mut_doc *doc, yyjson_mut_val *step, const char *csv) {
    if (!csv || csv[0] == '\0') {
        return;
    }
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    const char *p = csv;
    while (*p != '\0') {
        const char *sep = p;
        while (*sep != '\0' && *sep != ',' && *sep != '+') {
            sep++;
        }
        size_t len = (size_t)(sep - p);
        if (len > 0u && len < 32u) {
            char tok[32];
            memcpy(tok, p, len);
            tok[len] = '\0';
            trim_inplace(tok);
            if (tok[0] != '\0') {
                yyjson_mut_arr_add_strcpy(doc, arr, tok);
            }
        }
        if (*sep == '\0') {
            break;
        }
        p = sep + 1;
    }
    yyjson_mut_obj_add_val(doc, step, "modifiers", arr);
}

static void append_act_common_blocks(yyjson_mut_doc *doc, yyjson_mut_val *root, const CliPostActOpts *o) {
    if (o->focus_policy) {
        yyjson_mut_obj_add_str(doc, root, "focusPolicy", o->focus_policy);
    }
    if (o->ignore_modal) {
        yyjson_mut_obj_add_bool(doc, root, "ignoreModal", true);
    }
    if (o->settle_ms > 0u || (o->ocr_appear && o->ocr_appear[0] != '\0')) {
        yyjson_mut_val *w = yyjson_mut_obj(doc);
        if (o->settle_ms > 0u) {
            yyjson_mut_obj_add_uint(doc, w, "settleMs", o->settle_ms);
        }
        if (o->ocr_appear && o->ocr_appear[0] != '\0') {
            yyjson_mut_obj_add_str(doc, w, "ocrAppear", o->ocr_appear);
        }
        if (o->wait_timeout_ms > 0u) {
            yyjson_mut_obj_add_uint(doc, w, "timeoutMs", o->wait_timeout_ms);
        }
        yyjson_mut_obj_add_val(doc, root, "wait", w);
    }
    if (o->return_ax || o->return_screenshot) {
        yyjson_mut_val *ret = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_bool(doc, ret, "ax", o->return_ax);
        yyjson_mut_obj_add_str(doc, ret, "axFormat", "compact");
        yyjson_mut_obj_add_bool(doc, ret, "screenshot", o->return_screenshot);
        if (o->som) yyjson_mut_obj_add_bool(doc, ret, "som", true);
        if (o->grid) yyjson_mut_obj_add_bool(doc, ret, "grid", true);
        yyjson_mut_obj_add_val(doc, root, "return", ret);
    }
}

static int finish_act_or_wait_request(
    const CliGlobal *g,
    const char *endpoint,
    const char *req_json,
    size_t req_len,
    uint32_t wait_timeout_ms,
    const char *out_path,
    bool print_clipboard
) {
    FcGuiServerEntry target;
    if (!resolve_cli_target(g, &target)) {
        return 1;
    }

    uint32_t http_to = g->timeout_ms;
    if (wait_timeout_ms > 0u && wait_timeout_ms + 5000u > http_to) {
        http_to = wait_timeout_ms + 5000u;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    int rc = perform_request(g, &target, "POST", endpoint, "application/json",
                             NULL, (const uint8_t *)req_json, req_len, http_to, &resp);
    if (rc != 0) {
        if (resp.status != 0) {
            report_http_error(g, &resp);
        }
        fc_gui_http_resp_free(&resp);
        return rc;
    }

    yyjson_doc *rdoc = (resp.body && resp.body_len > 0u)
        ? yyjson_read((const char *)resp.body, resp.body_len, 0)
        : NULL;
    if (out_path && rdoc) {
        if (!save_base64_image_from_json(yyjson_doc_get_root(rdoc), out_path, false)) {
            yyjson_doc_free(rdoc);
            fc_gui_http_resp_free(&resp);
            return 1;
        }
    }

    if (g->json) {
        print_raw_json_stdout(resp.body, resp.body_len);
    } else if (!g->quiet && rdoc) {
        yyjson_val *r = yyjson_doc_get_root(rdoc);
        if (print_clipboard) {
            const char *clip = yyjson_get_str(yyjson_obj_get(r, "clipboard"));
            if (!clip) {
                yyjson_val *res = yyjson_obj_get(r, "results");
                if (res && yyjson_is_arr(res) && yyjson_arr_size(res) > 0u) {
                    yyjson_val *first = yyjson_arr_get_first(res);
                    clip = yyjson_get_str(yyjson_obj_get(first, "clipboardText"));
                    if (!clip) {
                        clip = yyjson_get_str(yyjson_obj_get(first, "text"));
                    }
                    if (!clip) {
                        clip = yyjson_get_str(yyjson_obj_get(first, "detail"));
                    }
                }
            }
            if (clip) {
                fputs(clip, stdout);
                if (clip[0] != '\0' && clip[strlen(clip) - 1u] != '\n') {
                    fputc('\n', stdout);
                }
            }
            fflush(stdout);
        } else {
            uint64_t elapsed = yyjson_get_uint(yyjson_obj_get(r, "elapsedMs"));
            const char *sid = yyjson_get_str(yyjson_obj_get(r, "snapshotId"));
            printf("OK (%llu ms)%s%s%s%s\n",
                   (unsigned long long)elapsed,
                   (sid && sid[0]) ? " snapshot=" : "",
                   (sid && sid[0]) ? sid : "",
                   out_path ? " saved=" : "",
                   out_path ? out_path : "");
            yyjson_val *ax = yyjson_obj_get(r, "ax");
            const char *compact = ax ? yyjson_get_str(yyjson_obj_get(ax, "compactText")) : NULL;
            if (compact && compact[0] != '\0') {
                fputs(compact, stdout);
                if (compact[strlen(compact) - 1u] != '\n') {
                    fputc('\n', stdout);
                }
            }
            fflush(stdout);
        }
    }

    if (rdoc) {
        yyjson_doc_free(rdoc);
    }
    fc_gui_http_resp_free(&resp);
    return 0;
}

static int cmd_click(const CliGlobal *g, int argc, char **argv) {
    const char *ref = NULL;
    const char *text = NULL;
    const char *snapshot_id = NULL;
    const char *space = NULL;
    const char *button = "left";
    const char *mods = NULL;
    const char *mode = NULL;
    uint32_t window_id = 0u;
    uint32_t count = 1u;
    bool has_x = false;
    bool has_y = false;
    double x = 0.0;
    double y = 0.0;
    bool has_rebind = false;
    bool rebind = true;
    bool allow_moved = false;
    CliPostActOpts common;
    memset(&common, 0, sizeof(common));

    for (int i = 1; i < argc; i++) {
        bool handled = false;
        if (!parse_common_act_opt(argc, argv, &i, &common, &handled)) return 2;
        if (handled) continue;

        const char *val = NULL;
        if (is_opt_name(argv[i], "--ref")) {
            if (!match_opt_val(argc, argv, &i, "--ref", &val)) return 2;
            ref = val;
        } else if (is_opt_name(argv[i], "--text")) {
            if (!match_opt_val(argc, argv, &i, "--text", &val)) return 2;
            text = val;
        } else if (is_opt_name(argv[i], "--x")) {
            if (!match_opt_val(argc, argv, &i, "--x", &val) || !parse_double_str(val, &x)) {
                fprintf(stderr, "Invalid --x\n");
                return 2;
            }
            has_x = true;
        } else if (is_opt_name(argv[i], "--y")) {
            if (!match_opt_val(argc, argv, &i, "--y", &val) || !parse_double_str(val, &y)) {
                fprintf(stderr, "Invalid --y\n");
                return 2;
            }
            has_y = true;
        } else if (is_opt_name(argv[i], "--space")) {
            if (!match_opt_val(argc, argv, &i, "--space", &val)) return 2;
            space = val;
        } else if (is_opt_name(argv[i], "--snapshot")) {
            if (!match_opt_val(argc, argv, &i, "--snapshot", &val)) return 2;
            snapshot_id = val;
        } else if (is_opt_name(argv[i], "--window")) {
            if (!match_opt_val(argc, argv, &i, "--window", &val) || !parse_u32_str(val, &window_id)) {
                fprintf(stderr, "Invalid --window\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--button")) {
            if (!match_opt_val(argc, argv, &i, "--button", &val)) return 2;
            button = val;
        } else if (is_opt_name(argv[i], "--count")) {
            if (!match_opt_val(argc, argv, &i, "--count", &val) || !parse_u32_str(val, &count) || count == 0u || count > 3u) {
                fprintf(stderr, "Invalid --count (expected 1..3)\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--mods") || is_opt_name(argv[i], "--modifiers")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "--mods") ? "--mods" : "--modifiers", &val)) return 2;
            mods = val;
        } else if (is_opt_name(argv[i], "--mode")) {
            if (!match_opt_val(argc, argv, &i, "--mode", &val)) return 2;
            mode = val;
        } else if (strcmp(argv[i], "--no-rebind") == 0) {
            has_rebind = true;
            rebind = false;
        } else if (strcmp(argv[i], "--allow-moved") == 0) {
            allow_moved = true;
        } else {
            fprintf(stderr, "Unknown click option: %s\n", argv[i]);
            return 2;
        }
    }

    if (!ref && !(has_x && has_y) && (!text || text[0] == '\0')) {
        fprintf(stderr, "click requires --ref <id>, --x <X> --y <Y>, or --text <str>\n");
        return 2;
    }

    const char *action = "click";
    if (strcasecmp(button, "right") == 0 && count == 1u) {
        action = "right_click";
    } else if (strcasecmp(button, "left") == 0 && count == 2u) {
        action = "double_click";
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return 1;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *steps = yyjson_mut_arr(doc);
    yyjson_mut_val *step = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, step, "action", action);
    if (ref) yyjson_mut_obj_add_str(doc, step, "ref", ref);
    if (text && text[0] != '\0') yyjson_mut_obj_add_str(doc, step, "text", text);
    if (snapshot_id) yyjson_mut_obj_add_str(doc, step, "snapshotId", snapshot_id);
    if (window_id > 0u) yyjson_mut_obj_add_uint(doc, step, "windowId", window_id);
    if (has_x && has_y) {
        yyjson_mut_obj_add_real(doc, step, "x", x);
        yyjson_mut_obj_add_real(doc, step, "y", y);
    }
    if (space) yyjson_mut_obj_add_str(doc, step, "space", space);
    yyjson_mut_obj_add_str(doc, step, "button", button);
    yyjson_mut_obj_add_uint(doc, step, "clickCount", count);
    if (mods) append_modifiers_csv(doc, step, mods);
    if (mode) yyjson_mut_obj_add_str(doc, step, "mode", mode);
    if (has_rebind) yyjson_mut_obj_add_bool(doc, step, "rebind", rebind);
    if (allow_moved) yyjson_mut_obj_add_bool(doc, step, "allowMoved", true);
    yyjson_mut_arr_append(steps, step);
    yyjson_mut_obj_add_val(doc, root, "steps", steps);
    append_act_common_blocks(doc, root, &common);

    size_t jlen = 0u;
    char *js = yyjson_mut_to_str(doc, &jlen);
    yyjson_mut_doc_free(doc);
    if (!js) return 1;
    int rc = finish_act_or_wait_request(g, "/api/gui/act", js, jlen, common.wait_timeout_ms, common.out_path, false);
    free(js);
    return rc;
}

static int cmd_type(const CliGlobal *g, int argc, char **argv) {
    const char *text = NULL;
    const char *ref = NULL;
    const char *snapshot_id = NULL;
    uint32_t window_id = 0u;
    bool clear_first = false;
    bool submit = false;
    bool sensitive = false;
    const char *method = NULL;
    const char *mode = NULL;
    CliPostActOpts common;
    memset(&common, 0, sizeof(common));

    for (int i = 1; i < argc; i++) {
        bool handled = false;
        if (!parse_common_act_opt(argc, argv, &i, &common, &handled)) return 2;
        if (handled) continue;

        const char *val = NULL;
        if (strcmp(argv[i], "--") == 0) {
            if (i + 1 < argc) {
                text = argv[++i];
            }
            break;
        } else if (is_opt_name(argv[i], "--text")) {
            if (!match_opt_val(argc, argv, &i, "--text", &val)) return 2;
            text = val;
        } else if (is_opt_name(argv[i], "--ref")) {
            if (!match_opt_val(argc, argv, &i, "--ref", &val)) return 2;
            ref = val;
        } else if (is_opt_name(argv[i], "--snapshot")) {
            if (!match_opt_val(argc, argv, &i, "--snapshot", &val)) return 2;
            snapshot_id = val;
        } else if (is_opt_name(argv[i], "--window")) {
            if (!match_opt_val(argc, argv, &i, "--window", &val) || !parse_u32_str(val, &window_id)) {
                fprintf(stderr, "Invalid --window\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--clear") == 0) {
            clear_first = true;
        } else if (strcmp(argv[i], "--submit") == 0) {
            submit = true;
        } else if (strcmp(argv[i], "--sensitive") == 0) {
            sensitive = true;
        } else if (is_opt_name(argv[i], "--method")) {
            if (!match_opt_val(argc, argv, &i, "--method", &val)) return 2;
            method = val;
        } else if (is_opt_name(argv[i], "--mode")) {
            if (!match_opt_val(argc, argv, &i, "--mode", &val)) return 2;
            mode = val;
        } else if (argv[i][0] != '-' && !text) {
            text = argv[i];
        } else {
            fprintf(stderr, "Unknown type option: %s\n", argv[i]);
            return 2;
        }
    }

    if (!text) {
        fprintf(stderr, "type requires <text> or --text <text>\n");
        return 2;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return 1;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *steps = yyjson_mut_arr(doc);
    yyjson_mut_val *step = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, step, "action", "type");
    yyjson_mut_obj_add_str(doc, step, "text", text);
    if (ref) yyjson_mut_obj_add_str(doc, step, "ref", ref);
    if (snapshot_id) yyjson_mut_obj_add_str(doc, step, "snapshotId", snapshot_id);
    if (window_id > 0u) yyjson_mut_obj_add_uint(doc, step, "windowId", window_id);
    if (clear_first) yyjson_mut_obj_add_bool(doc, step, "clearFirst", true);
    if (submit) yyjson_mut_obj_add_bool(doc, step, "submit", true);
    if (sensitive) yyjson_mut_obj_add_bool(doc, step, "sensitive", true);
    if (method) yyjson_mut_obj_add_str(doc, step, "method", method);
    if (mode) yyjson_mut_obj_add_str(doc, step, "mode", mode);
    yyjson_mut_arr_append(steps, step);
    yyjson_mut_obj_add_val(doc, root, "steps", steps);
    append_act_common_blocks(doc, root, &common);

    size_t jlen = 0u;
    char *js = yyjson_mut_to_str(doc, &jlen);
    yyjson_mut_doc_free(doc);
    if (!js) return 1;
    int rc = finish_act_or_wait_request(g, "/api/gui/act", js, jlen, common.wait_timeout_ms, common.out_path, false);
    free(js);
    return rc;
}

static int cmd_key(const CliGlobal *g, int argc, char **argv) {
    const char *combo = NULL;
    uint32_t window_id = 0u;
    CliPostActOpts common;
    memset(&common, 0, sizeof(common));

    for (int i = 1; i < argc; i++) {
        bool handled = false;
        if (!parse_common_act_opt(argc, argv, &i, &common, &handled)) return 2;
        if (handled) continue;

        const char *val = NULL;
        if (is_opt_name(argv[i], "--combo") || is_opt_name(argv[i], "--key")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "--key") ? "--key" : "--combo", &val)) return 2;
            combo = val;
        } else if (is_opt_name(argv[i], "--window")) {
            if (!match_opt_val(argc, argv, &i, "--window", &val) || !parse_u32_str(val, &window_id)) {
                fprintf(stderr, "Invalid --window\n");
                return 2;
            }
        } else if (argv[i][0] != '-' && !combo) {
            combo = argv[i];
        } else {
            fprintf(stderr, "Unknown key option: %s\n", argv[i]);
            return 2;
        }
    }

    if (!combo || combo[0] == '\0') {
        fprintf(stderr, "key requires <combo> (e.g. primary+s, shift+tab, enter)\n");
        return 2;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return 1;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *steps = yyjson_mut_arr(doc);
    yyjson_mut_val *step = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, step, "action", "key");
    yyjson_mut_obj_add_str(doc, step, "combo", combo);
    yyjson_mut_obj_add_str(doc, step, "key", combo);
    if (window_id > 0u) yyjson_mut_obj_add_uint(doc, step, "windowId", window_id);
    yyjson_mut_arr_append(steps, step);
    yyjson_mut_obj_add_val(doc, root, "steps", steps);
    append_act_common_blocks(doc, root, &common);

    size_t jlen = 0u;
    char *js = yyjson_mut_to_str(doc, &jlen);
    yyjson_mut_doc_free(doc);
    if (!js) return 1;
    int rc = finish_act_or_wait_request(g, "/api/gui/act", js, jlen, common.wait_timeout_ms, common.out_path, false);
    free(js);
    return rc;
}

static int cmd_scroll(const CliGlobal *g, int argc, char **argv) {
    const char *ref = NULL;
    const char *snapshot_id = NULL;
    const char *space = NULL;
    const char *mods = NULL;
    uint32_t window_id = 0u;
    bool has_x = false, has_y = false;
    double x = 0.0, y = 0.0;
    int32_t dx = 0, dy = 0;
    bool has_delta = false;
    CliPostActOpts common;
    memset(&common, 0, sizeof(common));

    for (int i = 1; i < argc; i++) {
        bool handled = false;
        if (!parse_common_act_opt(argc, argv, &i, &common, &handled)) return 2;
        if (handled) continue;

        const char *val = NULL;
        if (is_opt_name(argv[i], "--ref")) {
            if (!match_opt_val(argc, argv, &i, "--ref", &val)) return 2;
            ref = val;
        } else if (is_opt_name(argv[i], "--snapshot")) {
            if (!match_opt_val(argc, argv, &i, "--snapshot", &val)) return 2;
            snapshot_id = val;
        } else if (is_opt_name(argv[i], "--window")) {
            if (!match_opt_val(argc, argv, &i, "--window", &val) || !parse_u32_str(val, &window_id)) {
                fprintf(stderr, "Invalid --window\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--x")) {
            if (!match_opt_val(argc, argv, &i, "--x", &val) || !parse_double_str(val, &x)) {
                fprintf(stderr, "Invalid --x\n");
                return 2;
            }
            has_x = true;
        } else if (is_opt_name(argv[i], "--y")) {
            if (!match_opt_val(argc, argv, &i, "--y", &val) || !parse_double_str(val, &y)) {
                fprintf(stderr, "Invalid --y\n");
                return 2;
            }
            has_y = true;
        } else if (is_opt_name(argv[i], "--space")) {
            if (!match_opt_val(argc, argv, &i, "--space", &val)) return 2;
            space = val;
        } else if (is_opt_name(argv[i], "--dx")) {
            if (!match_opt_val(argc, argv, &i, "--dx", &val) || !parse_i32_str(val, &dx)) {
                fprintf(stderr, "Invalid --dx\n");
                return 2;
            }
            has_delta = true;
        } else if (is_opt_name(argv[i], "--dy")) {
            if (!match_opt_val(argc, argv, &i, "--dy", &val) || !parse_i32_str(val, &dy)) {
                fprintf(stderr, "Invalid --dy\n");
                return 2;
            }
            has_delta = true;
        } else if (is_opt_name(argv[i], "--mods") || is_opt_name(argv[i], "--modifiers")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "--mods") ? "--mods" : "--modifiers", &val)) return 2;
            mods = val;
        } else {
            fprintf(stderr, "Unknown scroll option: %s\n", argv[i]);
            return 2;
        }
    }

    if (!has_delta) {
        fprintf(stderr, "scroll requires --dy <px> and/or --dx <px>\n");
        return 2;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return 1;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *steps = yyjson_mut_arr(doc);
    yyjson_mut_val *step = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, step, "action", "scroll");
    if (ref) yyjson_mut_obj_add_str(doc, step, "ref", ref);
    if (snapshot_id) yyjson_mut_obj_add_str(doc, step, "snapshotId", snapshot_id);
    if (window_id > 0u) yyjson_mut_obj_add_uint(doc, step, "windowId", window_id);
    if (has_x && has_y) {
        yyjson_mut_obj_add_real(doc, step, "x", x);
        yyjson_mut_obj_add_real(doc, step, "y", y);
    }
    if (space) yyjson_mut_obj_add_str(doc, step, "space", space);
    yyjson_mut_obj_add_sint(doc, step, "dx", dx);
    yyjson_mut_obj_add_sint(doc, step, "dy", dy);
    if (mods) append_modifiers_csv(doc, step, mods);
    yyjson_mut_arr_append(steps, step);
    yyjson_mut_obj_add_val(doc, root, "steps", steps);
    append_act_common_blocks(doc, root, &common);

    size_t jlen = 0u;
    char *js = yyjson_mut_to_str(doc, &jlen);
    yyjson_mut_doc_free(doc);
    if (!js) return 1;
    int rc = finish_act_or_wait_request(g, "/api/gui/act", js, jlen, common.wait_timeout_ms, common.out_path, false);
    free(js);
    return rc;
}

static int cmd_drag(const CliGlobal *g, int argc, char **argv) {
    bool has_from = false, has_to = false;
    double fx = 0.0, fy = 0.0, tx = 0.0, ty = 0.0;
    const char *space = NULL;
    const char *snapshot_id = NULL;
    const char *button = "left";
    const char *mods = NULL;
    uint32_t window_id = 0u;
    uint32_t duration_ms = 250u;
    CliPostActOpts common;
    memset(&common, 0, sizeof(common));

    for (int i = 1; i < argc; i++) {
        bool handled = false;
        if (!parse_common_act_opt(argc, argv, &i, &common, &handled)) return 2;
        if (handled) continue;

        const char *val = NULL;
        if (is_opt_name(argv[i], "--from")) {
            if (!match_opt_val(argc, argv, &i, "--from", &val) || !parse_point_pair(val, &fx, &fy)) {
                fprintf(stderr, "Invalid --from (expected x1,y1)\n");
                return 2;
            }
            has_from = true;
        } else if (is_opt_name(argv[i], "--to")) {
            if (!match_opt_val(argc, argv, &i, "--to", &val) || !parse_point_pair(val, &tx, &ty)) {
                fprintf(stderr, "Invalid --to (expected x2,y2)\n");
                return 2;
            }
            has_to = true;
        } else if (is_opt_name(argv[i], "--space")) {
            if (!match_opt_val(argc, argv, &i, "--space", &val)) return 2;
            space = val;
        } else if (is_opt_name(argv[i], "--snapshot")) {
            if (!match_opt_val(argc, argv, &i, "--snapshot", &val)) return 2;
            snapshot_id = val;
        } else if (is_opt_name(argv[i], "--window")) {
            if (!match_opt_val(argc, argv, &i, "--window", &val) || !parse_u32_str(val, &window_id)) {
                fprintf(stderr, "Invalid --window\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--button")) {
            if (!match_opt_val(argc, argv, &i, "--button", &val)) return 2;
            button = val;
        } else if (is_opt_name(argv[i], "--duration-ms")) {
            if (!match_opt_val(argc, argv, &i, "--duration-ms", &val) || !parse_u32_str(val, &duration_ms)) {
                fprintf(stderr, "Invalid --duration-ms\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--mods") || is_opt_name(argv[i], "--modifiers")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "--mods") ? "--mods" : "--modifiers", &val)) return 2;
            mods = val;
        } else {
            fprintf(stderr, "Unknown drag option: %s\n", argv[i]);
            return 2;
        }
    }

    if (!has_from || !has_to) {
        fprintf(stderr, "drag requires --from x1,y1 --to x2,y2\n");
        return 2;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return 1;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *steps = yyjson_mut_arr(doc);
    yyjson_mut_val *step = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, step, "action", "drag");
    yyjson_mut_obj_add_real(doc, step, "x", fx);
    yyjson_mut_obj_add_real(doc, step, "y", fy);
    yyjson_mut_obj_add_real(doc, step, "toX", tx);
    yyjson_mut_obj_add_real(doc, step, "toY", ty);
    if (space) yyjson_mut_obj_add_str(doc, step, "space", space);
    if (snapshot_id) yyjson_mut_obj_add_str(doc, step, "snapshotId", snapshot_id);
    if (window_id > 0u) yyjson_mut_obj_add_uint(doc, step, "windowId", window_id);
    yyjson_mut_obj_add_str(doc, step, "button", button);
    yyjson_mut_obj_add_uint(doc, step, "durationMs", duration_ms);
    if (mods) append_modifiers_csv(doc, step, mods);
    yyjson_mut_arr_append(steps, step);
    yyjson_mut_obj_add_val(doc, root, "steps", steps);
    append_act_common_blocks(doc, root, &common);

    size_t jlen = 0u;
    char *js = yyjson_mut_to_str(doc, &jlen);
    yyjson_mut_doc_free(doc);
    if (!js) return 1;
    int rc = finish_act_or_wait_request(g, "/api/gui/act", js, jlen, common.wait_timeout_ms, common.out_path, false);
    free(js);
    return rc;
}

static int cmd_focus(const CliGlobal *g, int argc, char **argv) {
    uint32_t window_id = 0u;
    const char *app_name = NULL;

    for (int i = 1; i < argc; i++) {
        const char *val = NULL;
        if (is_opt_name(argv[i], "--window")) {
            if (!match_opt_val(argc, argv, &i, "--window", &val) || !parse_u32_str(val, &window_id)) {
                fprintf(stderr, "Invalid --window\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--app")) {
            if (!match_opt_val(argc, argv, &i, "--app", &val)) return 2;
            app_name = val;
        } else {
            fprintf(stderr, "Unknown focus option: %s\n", argv[i]);
            return 2;
        }
    }

    if (window_id == 0u && (!app_name || app_name[0] == '\0')) {
        fprintf(stderr, "focus requires --window <id> or --app <name>\n");
        return 2;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return 1;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *steps = yyjson_mut_arr(doc);
    yyjson_mut_val *step = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, step, "action", "focus_window");
    if (window_id > 0u) yyjson_mut_obj_add_uint(doc, step, "windowId", window_id);
    if (app_name) yyjson_mut_obj_add_str(doc, step, "appName", app_name);
    yyjson_mut_arr_append(steps, step);
    yyjson_mut_obj_add_val(doc, root, "steps", steps);

    size_t jlen = 0u;
    char *js = yyjson_mut_to_str(doc, &jlen);
    yyjson_mut_doc_free(doc);
    if (!js) return 1;
    int rc = finish_act_or_wait_request(g, "/api/gui/act", js, jlen, 0u, NULL, false);
    free(js);
    return rc;
}

static int cmd_wait(const CliGlobal *g, int argc, char **argv) {
    uint32_t settle_ms = 0u;
    double screen_change = 0.0;
    bool has_screen_change = false;
    const char *ax_appear = NULL;
    const char *ax_disappear = NULL;
    const char *ocr_appear = NULL;
    const char *role = NULL;
    const char *identifier = NULL;
    uint32_t window_id = 0u;
    uint32_t timeout_ms = 5000u;
    bool return_ax = false;
    bool return_screenshot = false;
    bool som = false;
    bool grid = false;
    const char *out_path = NULL;

    for (int i = 1; i < argc; i++) {
        const char *val = NULL;
        if (is_opt_name(argv[i], "--settle")) {
            if (!match_opt_val(argc, argv, &i, "--settle", &val) || !parse_u32_str(val, &settle_ms)) {
                fprintf(stderr, "Invalid --settle\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--screen-change")) {
            if (!match_opt_val(argc, argv, &i, "--screen-change", &val) || !parse_double_str(val, &screen_change)) {
                fprintf(stderr, "Invalid --screen-change\n");
                return 2;
            }
            has_screen_change = true;
        } else if (is_opt_name(argv[i], "--ax-appear")) {
            if (!match_opt_val(argc, argv, &i, "--ax-appear", &val)) return 2;
            ax_appear = val;
        } else if (is_opt_name(argv[i], "--ax-disappear")) {
            if (!match_opt_val(argc, argv, &i, "--ax-disappear", &val)) return 2;
            ax_disappear = val;
        } else if (is_opt_name(argv[i], "--ocr-appear")) {
            if (!match_opt_val(argc, argv, &i, "--ocr-appear", &val)) return 2;
            ocr_appear = val;
        } else if (is_opt_name(argv[i], "--role")) {
            if (!match_opt_val(argc, argv, &i, "--role", &val)) return 2;
            role = val;
        } else if (is_opt_name(argv[i], "--identifier")) {
            if (!match_opt_val(argc, argv, &i, "--identifier", &val)) return 2;
            identifier = val;
        } else if (is_opt_name(argv[i], "--window")) {
            if (!match_opt_val(argc, argv, &i, "--window", &val) || !parse_u32_str(val, &window_id)) {
                fprintf(stderr, "Invalid --window\n");
                return 2;
            }
        } else if (is_opt_name(argv[i], "--timeout")) {
            if (!match_opt_val(argc, argv, &i, "--timeout", &val) || !parse_u32_str(val, &timeout_ms)) {
                fprintf(stderr, "Invalid --timeout\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--return-ax") == 0) {
            return_ax = true;
        } else if (strcmp(argv[i], "--return-screenshot") == 0) {
            return_screenshot = true;
        } else if (strcmp(argv[i], "--som") == 0) {
            som = true;
        } else if (strcmp(argv[i], "--grid") == 0) {
            grid = true;
        } else if (is_opt_name(argv[i], "--out") || is_opt_name(argv[i], "-o")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "-o") ? "-o" : "--out", &val)) return 2;
            out_path = val;
            return_screenshot = true;
        } else {
            fprintf(stderr, "Unknown wait option: %s\n", argv[i]);
            return 2;
        }
    }

    if (settle_ms == 0u && !has_screen_change && !ax_appear && !ax_disappear && !ocr_appear) {
        fprintf(stderr, "wait requires --settle, --screen-change, --ax-appear, --ax-disappear, or --ocr-appear\n");
        return 2;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return 1;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *w = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, w, "timeoutMs", timeout_ms);
    if (settle_ms > 0u) yyjson_mut_obj_add_uint(doc, w, "settleMs", settle_ms);
    if (has_screen_change) yyjson_mut_obj_add_real(doc, w, "minScreenChangePct", screen_change);
    if (window_id > 0u) yyjson_mut_obj_add_uint(doc, w, "windowId", window_id);
    if (ocr_appear && ocr_appear[0] != '\0') yyjson_mut_obj_add_str(doc, w, "ocrAppear", ocr_appear);
    if (ax_appear) {
        yyjson_mut_val *aa = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, aa, "nameContains", ax_appear);
        if (role) yyjson_mut_obj_add_str(doc, aa, "role", role);
        if (identifier) yyjson_mut_obj_add_str(doc, aa, "identifier", identifier);
        yyjson_mut_obj_add_val(doc, w, "axAppear", aa);
    }
    if (ax_disappear) {
        yyjson_mut_val *ad = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, ad, "nameContains", ax_disappear);
        if (role) yyjson_mut_obj_add_str(doc, ad, "role", role);
        if (identifier) yyjson_mut_obj_add_str(doc, ad, "identifier", identifier);
        yyjson_mut_obj_add_val(doc, w, "axDisappear", ad);
    }
    yyjson_mut_obj_add_val(doc, root, "wait", w);

    if (return_ax || return_screenshot) {
        yyjson_mut_val *ret = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_bool(doc, ret, "ax", return_ax);
        yyjson_mut_obj_add_str(doc, ret, "axFormat", "compact");
        yyjson_mut_obj_add_bool(doc, ret, "screenshot", return_screenshot);
        if (som) yyjson_mut_obj_add_bool(doc, ret, "som", true);
        if (grid) yyjson_mut_obj_add_bool(doc, ret, "grid", true);
        yyjson_mut_obj_add_val(doc, root, "return", ret);
    }

    size_t jlen = 0u;
    char *js = yyjson_mut_to_str(doc, &jlen);
    yyjson_mut_doc_free(doc);
    if (!js) return 1;
    int rc = finish_act_or_wait_request(g, "/api/gui/wait", js, jlen, timeout_ms, out_path, false);
    free(js);
    return rc;
}

static int cmd_inspect(const CliGlobal *g, int argc, char **argv) {
    bool has_x = false, has_y = false;
    double x = 0.0, y = 0.0;
    const char *space = NULL;
    const char *snapshot_id = NULL;
    const char *out_path = NULL;
    bool crop = false;
    uint32_t pad = 0u;
    bool has_pad = false;

    for (int i = 1; i < argc; i++) {
        const char *val = NULL;
        if (is_opt_name(argv[i], "--x")) {
            if (!match_opt_val(argc, argv, &i, "--x", &val) || !parse_double_str(val, &x)) {
                fprintf(stderr, "Invalid --x\n");
                return 2;
            }
            has_x = true;
        } else if (is_opt_name(argv[i], "--y")) {
            if (!match_opt_val(argc, argv, &i, "--y", &val) || !parse_double_str(val, &y)) {
                fprintf(stderr, "Invalid --y\n");
                return 2;
            }
            has_y = true;
        } else if (is_opt_name(argv[i], "--space")) {
            if (!match_opt_val(argc, argv, &i, "--space", &val)) return 2;
            space = val;
        } else if (is_opt_name(argv[i], "--snapshot")) {
            if (!match_opt_val(argc, argv, &i, "--snapshot", &val)) return 2;
            snapshot_id = val;
        } else if (strcmp(argv[i], "--crop") == 0) {
            crop = true;
        } else if (is_opt_name(argv[i], "--pad")) {
            if (!match_opt_val(argc, argv, &i, "--pad", &val) || !parse_u32_str(val, &pad)) {
                fprintf(stderr, "Invalid --pad\n");
                return 2;
            }
            has_pad = true;
        } else if (is_opt_name(argv[i], "--out") || is_opt_name(argv[i], "-o")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "-o") ? "-o" : "--out", &val)) return 2;
            out_path = val;
            crop = true;
        } else {
            fprintf(stderr, "Unknown inspect option: %s\n", argv[i]);
            return 2;
        }
    }

    if (!has_x || !has_y) {
        fprintf(stderr, "inspect requires --x <X> --y <Y>\n");
        return 2;
    }

    StrBuf path;
    strbuf_init(&path);
    bool qok = strbuf_append_str(&path, "/api/gui/inspect") &&
               query_append_double(&path, "x", x) &&
               query_append_double(&path, "y", y);
    if (qok && space) qok = query_append_kv(&path, "space", space);
    if (qok && snapshot_id) qok = query_append_kv(&path, "snapshotId", snapshot_id);
    if (qok && crop) qok = query_append_kv(&path, "crop", "1");
    if (qok && has_pad) qok = query_append_u32(&path, "pad", pad);
    if (!qok) {
        strbuf_free(&path);
        return 1;
    }

    FcGuiServerEntry target;
    if (!resolve_cli_target(g, &target)) {
        strbuf_free(&path);
        return 1;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    int rc = perform_request(g, &target, "GET", path.data, NULL, NULL, NULL, 0u, 0u, &resp);
    strbuf_free(&path);
    if (rc != 0) {
        if (resp.status != 0) {
            report_http_error(g, &resp);
        }
        fc_gui_http_resp_free(&resp);
        return rc;
    }

    yyjson_doc *rdoc = (resp.body && resp.body_len > 0u)
        ? yyjson_read((const char *)resp.body, resp.body_len, 0)
        : NULL;
    if (out_path && rdoc) {
        if (!save_base64_image_from_json(yyjson_doc_get_root(rdoc), out_path, true)) {
            yyjson_doc_free(rdoc);
            fc_gui_http_resp_free(&resp);
            return 1;
        }
    }

    if (g->json) {
        print_raw_json_stdout(resp.body, resp.body_len);
    } else if (!g->quiet && rdoc) {
        yyjson_val *r = yyjson_doc_get_root(rdoc);
        yyjson_val *hp = yyjson_obj_get(r, "hostPoint");
        yyjson_val *node = yyjson_obj_get(r, "node");
        const char *role = node ? yyjson_get_str(yyjson_obj_get(node, "role")) : NULL;
        const char *name = node ? yyjson_get_str(yyjson_obj_get(node, "name")) : NULL;
        const char *ident = node ? yyjson_get_str(yyjson_obj_get(node, "identifier")) : NULL;
        printf("Point: (%.1f, %.1f) Window: %llu Role: %s Name: \"%s\" Id: %s%s%s\n",
               hp ? yyjson_get_num(yyjson_obj_get(hp, "x")) : x,
               hp ? yyjson_get_num(yyjson_obj_get(hp, "y")) : y,
               (unsigned long long)yyjson_get_uint(yyjson_obj_get(r, "windowId")),
               role ? role : "unknown",
               name ? name : "",
               (ident && ident[0]) ? ident : "-",
               out_path ? " Saved: " : "",
               out_path ? out_path : "");
        fflush(stdout);
    }

    if (rdoc) {
        yyjson_doc_free(rdoc);
    }
    fc_gui_http_resp_free(&resp);
    return 0;
}

static int cmd_clipboard(const CliGlobal *g, int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: fastcontrol gui clipboard <get | set <text>>\n");
        return 2;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return 1;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *steps = yyjson_mut_arr(doc);
    yyjson_mut_val *step = yyjson_mut_obj(doc);

    bool is_get = false;
    uint8_t *stdin_text = NULL;

    if (strcmp(argv[1], "get") == 0) {
        is_get = true;
        yyjson_mut_obj_add_str(doc, step, "action", "clipboard_get");
    } else if (strcmp(argv[1], "set") == 0) {
        const char *text = NULL;
        if (argc >= 3) {
            if (strcmp(argv[2], "-") == 0) {
                size_t slen = 0u;
                if (!cli_read_file_or_stdin("-", FC_CLI_MAX_INPUT_BYTES, &stdin_text, &slen)) {
                    yyjson_mut_doc_free(doc);
                    fprintf(stderr, "Failed to read clipboard text from stdin\n");
                    return 1;
                }
                text = (const char *)stdin_text;
            } else {
                text = argv[2];
            }
        }
        if (!text) {
            yyjson_mut_doc_free(doc);
            fprintf(stderr, "clipboard set requires <text> or -\n");
            return 2;
        }
        yyjson_mut_obj_add_str(doc, step, "action", "clipboard_set");
        yyjson_mut_obj_add_str(doc, step, "text", text);
    } else {
        yyjson_mut_doc_free(doc);
        fprintf(stderr, "Unknown clipboard action: %s (expected get or set)\n", argv[1]);
        return 2;
    }

    yyjson_mut_arr_append(steps, step);
    yyjson_mut_obj_add_val(doc, root, "steps", steps);

    size_t jlen = 0u;
    char *js = yyjson_mut_to_str(doc, &jlen);
    yyjson_mut_doc_free(doc);
    free(stdin_text);
    if (!js) return 1;

    int rc = finish_act_or_wait_request(g, "/api/gui/act", js, jlen, 0u, NULL, is_get);
    free(js);
    return rc;
}

static int cmd_batch(const CliGlobal *g, int argc, char **argv) {
    const char *file_path = NULL;
    const char *out_path = NULL;

    for (int i = 1; i < argc; i++) {
        const char *val = NULL;
        if (is_opt_name(argv[i], "--file") || is_opt_name(argv[i], "-f")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "-f") ? "-f" : "--file", &val)) return 2;
            file_path = val;
        } else if (is_opt_name(argv[i], "--out") || is_opt_name(argv[i], "-o")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "-o") ? "-o" : "--out", &val)) return 2;
            out_path = val;
        } else if ((strcmp(argv[i], "-") == 0 || argv[i][0] != '-') && !file_path) {
            file_path = argv[i];
        } else {
            fprintf(stderr, "Unknown batch option: %s\n", argv[i]);
            return 2;
        }
    }

    if (!file_path) {
        fprintf(stderr, "batch requires --file <path|->\n");
        return 2;
    }

    uint8_t *raw = NULL;
    size_t raw_len = 0u;
    if (!cli_read_file_or_stdin(file_path, FC_GUI_MAX_BODY_BYTES, &raw, &raw_len) || !raw) {
        fprintf(stderr, "Failed to read batch JSON from %s\n", file_path);
        return 1;
    }

    yyjson_doc *doc = yyjson_read((const char *)raw, raw_len, 0);
    if (!doc) {
        free(raw);
        fprintf(stderr, "Invalid JSON in batch input\n");
        return 2;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    char *req_json = NULL;
    size_t req_len = 0u;
    uint32_t wait_timeout = 0u;

    if (yyjson_is_arr(root)) {
        yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
        if (!mdoc) {
            yyjson_doc_free(doc);
            free(raw);
            return 1;
        }
        yyjson_mut_val *mroot = yyjson_mut_obj(mdoc);
        yyjson_mut_doc_set_root(mdoc, mroot);
        yyjson_mut_val *copied = yyjson_val_mut_copy(mdoc, root);
        yyjson_mut_obj_add_val(mdoc, mroot, "steps", copied);
        req_json = yyjson_mut_to_str(mdoc, &req_len);
        yyjson_mut_doc_free(mdoc);
    } else if (yyjson_is_obj(root)) {
        yyjson_val *w = yyjson_obj_get(root, "wait");
        if (w && yyjson_is_obj(w)) {
            wait_timeout = (uint32_t)yyjson_get_uint(yyjson_obj_get(w, "timeoutMs"));
        }
        req_json = (char *)raw;
        req_len = raw_len;
        raw = NULL;
    } else {
        yyjson_doc_free(doc);
        free(raw);
        fprintf(stderr, "Batch input must be a JSON object or array of steps\n");
        return 2;
    }

    yyjson_doc_free(doc);
    free(raw);
    if (!req_json) {
        return 1;
    }

    int rc = finish_act_or_wait_request(g, "/api/gui/act", req_json, req_len, wait_timeout, out_path, false);
    free(req_json);
    return rc;
}

/* =========================================================================
 * Main Entrypoint
 * ========================================================================= */

int fc_gui_cli_main(int argc, char **argv) {
    CliGlobal g;
    memset(&g, 0, sizeof(g));
    g.timeout_ms = 15000u;

    char **sub_argv = (char **)calloc((size_t)(argc + 1), sizeof(char *));
    if (!sub_argv) {
        return 1;
    }
    int sub_argc = 0;
    bool after_dashdash = false;

    for (int i = 1; i < argc; i++) {
        if (after_dashdash) {
            sub_argv[sub_argc++] = argv[i];
            continue;
        }
        if (strcmp(argv[i], "--") == 0) {
            after_dashdash = true;
            sub_argv[sub_argc++] = argv[i];
            continue;
        }
        const char *val = NULL;
        if (is_opt_name(argv[i], "--target") || is_opt_name(argv[i], "--host")) {
            if (!match_opt_val(argc, argv, &i, is_opt_name(argv[i], "--host") ? "--host" : "--target", &val)) {
                free(sub_argv);
                return 2;
            }
            g.target = val;
        } else if (is_opt_name(argv[i], "--url")) {
            if (!match_opt_val(argc, argv, &i, "--url", &val)) {
                free(sub_argv);
                return 2;
            }
            g.url = val;
        } else if (is_opt_name(argv[i], "--token")) {
            if (!match_opt_val(argc, argv, &i, "--token", &val)) {
                free(sub_argv);
                return 2;
            }
            g.token = val;
        } else if (is_opt_name(argv[i], "--token-file")) {
            if (!match_opt_val(argc, argv, &i, "--token-file", &val)) {
                free(sub_argv);
                return 2;
            }
            g.token_file = val;
        } else if (is_opt_name(argv[i], "--pin")) {
            if (!match_opt_val(argc, argv, &i, "--pin", &val)) {
                free(sub_argv);
                return 2;
            }
            g.pin = val;
        } else if (is_opt_name(argv[i], "--port")) {
            uint32_t p = 0u;
            if (!match_opt_val(argc, argv, &i, "--port", &val) || !parse_u32_str(val, &p) || p == 0u || p > 65535u) {
                fprintf(stderr, "Invalid --port\n");
                free(sub_argv);
                return 2;
            }
            g.port = (int)p;
        } else if (is_opt_name(argv[i], "--timeout-ms")) {
            uint32_t ms = 0u;
            if (!match_opt_val(argc, argv, &i, "--timeout-ms", &val) || !parse_u32_str(val, &ms) || ms < 500u || ms > 120000u) {
                fprintf(stderr, "Invalid --timeout-ms (expected 500..120000)\n");
                free(sub_argv);
                return 2;
            }
            g.timeout_ms = ms;
        } else if (strcmp(argv[i], "--insecure") == 0) {
            g.insecure = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            g.json = true;
        } else if (strcmp(argv[i], "--quiet") == 0 || strcmp(argv[i], "-q") == 0) {
            g.quiet = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            g.help = true;
        } else {
            sub_argv[sub_argc++] = argv[i];
        }
    }

    if (g.help || sub_argc == 0 || strcmp(sub_argv[0], "help") == 0) {
        print_gui_usage();
        free(sub_argv);
        return 0;
    }

    if (g.token_file && g.token_file[0] != '\0') {
        uint8_t *raw = NULL;
        size_t raw_len = 0u;
        if (!read_file_bounded(g.token_file, 4096u, &raw, &raw_len) || !raw) {
            fprintf(stderr, "Failed to read token file: %s\n", g.token_file);
            free(sub_argv);
            return 1;
        }
        size_t copy_n = (raw_len < sizeof(g.loaded_token) - 1u) ? raw_len : sizeof(g.loaded_token) - 1u;
        memcpy(g.loaded_token, raw, copy_n);
        g.loaded_token[copy_n] = '\0';
        free(raw);
        trim_inplace(g.loaded_token);
    }

    const char *cmd = sub_argv[0];
    int rc = 2;

    if (strcmp(cmd, "targets") == 0) {
        rc = cmd_targets(&g);
    } else if (strcmp(cmd, "status") == 0) {
        rc = cmd_simple_get(&g, "/api/gui/status", "status");
    } else if (strcmp(cmd, "displays") == 0) {
        rc = cmd_simple_get(&g, "/api/gui/displays", "displays");
    } else if (strcmp(cmd, "windows") == 0) {
        rc = cmd_simple_get(&g, "/api/gui/windows", "windows");
    } else if (strcmp(cmd, "screenshot") == 0) {
        rc = cmd_screenshot(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "ax") == 0) {
        rc = cmd_ax(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "ocr") == 0) {
        rc = cmd_ocr(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "observe") == 0) {
        rc = cmd_observe(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "click") == 0) {
        rc = cmd_click(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "type") == 0) {
        rc = cmd_type(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "key") == 0) {
        rc = cmd_key(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "scroll") == 0) {
        rc = cmd_scroll(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "drag") == 0) {
        rc = cmd_drag(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "focus") == 0) {
        rc = cmd_focus(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "wait") == 0) {
        rc = cmd_wait(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "inspect") == 0) {
        rc = cmd_inspect(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "clipboard") == 0) {
        rc = cmd_clipboard(&g, sub_argc, sub_argv);
    } else if (strcmp(cmd, "batch") == 0) {
        rc = cmd_batch(&g, sub_argc, sub_argv);
    } else {
        fprintf(stderr, "Unknown gui subcommand: %s\n", cmd);
        print_gui_usage();
        rc = 2;
    }

    free(sub_argv);
    return rc;
}
