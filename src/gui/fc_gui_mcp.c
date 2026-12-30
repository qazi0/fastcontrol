/*
 * fastcontrol: Native C17 MCP Stdio JSON-RPC 2.0 Server (`fastcontrol mcp`)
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
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#define FC_MCP_MAX_LINE_BYTES      (4u * 1024u * 1024u)
#define FC_MCP_DEFAULT_TIMEOUT_MS  15000u
#define FC_MCP_PROBE_TIMEOUT_MS    2500u
#define FC_MCP_SERVER_VERSION      "0.7.0"

typedef struct McpState {
    char default_target[128];
    int default_port;
    char protocol_version[32];
    bool use_structured;
    bool initialized;
} McpState;

static char *mcp_base64_encode(const uint8_t *src, size_t len, size_t *out_len) {
    if (out_len) {
        *out_len = 0u;
    }
    if (!src || len == 0u) {
        char *empty = (char *)calloc(1u, 1u);
        return empty;
    }
    if (len > (SIZE_MAX / 4u) * 3u - 16u) {
        return NULL;
    }
    size_t cap = ((len + 2u) / 3u) * 4u + 1u;
    char *out = (char *)malloc(cap);
    if (!out) {
        return NULL;
    }
    /* Encode in chunks of 3 * 16384 = 49152 bytes so EVP_EncodeBlock int len never overflows. */
    size_t in_off = 0u;
    size_t out_off = 0u;
    const size_t chunk_in = 49152u;
    while (in_off < len) {
        size_t take = len - in_off;
        if (take > chunk_in) {
            take = chunk_in;
        }
        int n = EVP_EncodeBlock((unsigned char *)(out + out_off), src + in_off, (int)take);
        if (n < 0) {
            free(out);
            return NULL;
        }
        out_off += (size_t)n;
        in_off += take;
    }
    out[out_off] = '\0';
    if (out_len) {
        *out_len = out_off;
    }
    return out;
}

static bool mcp_query_append_kv(StrBuf *q, const char *key, const char *val) {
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

static bool mcp_query_append_u64(StrBuf *q, const char *key, uint64_t val) {
    char buf[32];
    (void)snprintf(buf, sizeof(buf), "%llu", (unsigned long long)val);
    return mcp_query_append_kv(q, key, buf);
}

static bool mcp_query_append_double(StrBuf *q, const char *key, double val) {
    char buf[64];
    (void)snprintf(buf, sizeof(buf), "%.6g", val);
    return mcp_query_append_kv(q, key, buf);
}

static void mcp_write_json_doc(yyjson_mut_doc *doc) {
    size_t len = 0u;
    char *line = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
    if (!line) {
        return;
    }
    (void)fwrite(line, 1u, len, stdout);
    (void)fputc('\n', stdout);
    fflush(stdout);
    free(line);
}

static void mcp_add_id(yyjson_mut_doc *doc, yyjson_mut_val *resp, yyjson_val *id_val) {
    if (!id_val || yyjson_is_null(id_val)) {
        yyjson_mut_obj_add_null(doc, resp, "id");
    } else {
        yyjson_mut_val *copied = yyjson_val_mut_copy(doc, id_val);
        yyjson_mut_obj_add_val(doc, resp, "id", copied ? copied : yyjson_mut_null(doc));
    }
}

static void mcp_send_error(yyjson_val *id_val, int code, const char *msg) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    mcp_add_id(doc, root, id_val);
    yyjson_mut_val *err = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_sint(doc, err, "code", code);
    yyjson_mut_obj_add_str(doc, err, "message", msg ? msg : "Internal error");
    yyjson_mut_obj_add_val(doc, root, "error", err);
    mcp_write_json_doc(doc);
    yyjson_mut_doc_free(doc);
}

static void mcp_send_result(yyjson_val *id_val, yyjson_mut_doc *doc, yyjson_mut_val *result_obj) {
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    mcp_add_id(doc, root, id_val);
    yyjson_mut_obj_add_val(doc, root, "result", result_obj);
    mcp_write_json_doc(doc);
}

/* Deep-copy JSON object while stripping raw base64 image blobs so text/structuredContent never duplicates pixels. */
static yyjson_mut_val *copy_structured_without_base64(yyjson_mut_doc *doc, yyjson_val *src) {
    if (!doc || !src) {
        return NULL;
    }
    yyjson_mut_val *copy = yyjson_val_mut_copy(doc, src);
    if (!copy || !yyjson_mut_is_obj(copy)) {
        return copy;
    }
    yyjson_mut_obj_remove_key(copy, "cropImageBase64");
    yyjson_mut_val *img = yyjson_mut_obj_get(copy, "image");
    if (img && yyjson_mut_is_obj(img)) {
        yyjson_mut_obj_remove_key(img, "base64");
    }
    return copy;
}

static void mcp_send_tool_error(
    const McpState *st,
    yyjson_val *id_val,
    const char *code,
    const char *message,
    int http_status,
    const uint8_t *raw_body,
    size_t raw_len
) {
    (void)st;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *res = yyjson_mut_obj(doc);
    yyjson_mut_val *content = yyjson_mut_arr(doc);
    yyjson_mut_val *txt = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, txt, "type", "text");

    yyjson_doc *parsed = NULL;
    const char *err_img_b64 = NULL;
    const char *err_img_mime = NULL;

    /* Prefer preserving the server's structured recovery JSON (modals, snapshotId, diff)
     * while strictly stripping raw base64 image blobs out of the text block. */
    bool used_raw = false;
    if (raw_body && raw_len > 0u) {
        parsed = yyjson_read((const char *)raw_body, raw_len, 0);
        if (parsed) {
            yyjson_val *proot = yyjson_doc_get_root(parsed);
            if (proot && yyjson_is_obj(proot)) {
                yyjson_val *img = yyjson_obj_get(proot, "image");
                if (img && yyjson_is_obj(img) && !yyjson_get_bool(yyjson_obj_get(img, "omitted"))) {
                    err_img_b64 = yyjson_get_str(yyjson_obj_get(img, "base64"));
                    err_img_mime = yyjson_get_str(yyjson_obj_get(img, "mimeType"));
                }
                if (!err_img_b64 || err_img_b64[0] == '\0') {
                    err_img_b64 = yyjson_get_str(yyjson_obj_get(proot, "cropImageBase64"));
                    err_img_mime = yyjson_get_str(yyjson_obj_get(proot, "cropMimeType"));
                }
            }
            yyjson_mut_doc *sdoc = yyjson_mut_doc_new(NULL);
            if (sdoc) {
                yyjson_mut_val *cleaned = copy_structured_without_base64(sdoc, proot);
                if (cleaned) {
                    yyjson_mut_doc_set_root(sdoc, cleaned);
                    size_t slen = 0u;
                    char *sjs = yyjson_mut_to_str(sdoc, &slen);
                    if (sjs) {
                        yyjson_mut_obj_add_strncpy(doc, txt, "text", sjs, slen);
                        free(sjs);
                        used_raw = true;
                    }
                }
                yyjson_mut_doc_free(sdoc);
            }
        }
    }
    if (!used_raw) {
        yyjson_mut_doc *edoc = yyjson_mut_doc_new(NULL);
        if (edoc) {
            yyjson_mut_val *eroot = yyjson_mut_obj(edoc);
            yyjson_mut_doc_set_root(edoc, eroot);
            yyjson_mut_obj_add_bool(edoc, eroot, "ok", false);
            yyjson_mut_obj_add_str(edoc, eroot, "code", code ? code : "error");
            if (http_status > 0) {
                yyjson_mut_obj_add_sint(edoc, eroot, "httpStatus", http_status);
            }
            yyjson_mut_obj_add_str(edoc, eroot, "error", message ? message : "Tool call failed");
            size_t elen = 0u;
            char *ejs = yyjson_mut_to_str(edoc, &elen);
            yyjson_mut_doc_free(edoc);
            if (ejs) {
                yyjson_mut_obj_add_strncpy(doc, txt, "text", ejs, elen);
                free(ejs);
            } else {
                yyjson_mut_obj_add_str(doc, txt, "text", message ? message : "Tool call failed");
            }
        } else {
            yyjson_mut_obj_add_str(doc, txt, "text", message ? message : "Tool call failed");
        }
    }

    yyjson_mut_arr_append(content, txt);
    if (err_img_b64 && err_img_b64[0] != '\0') {
        yyjson_mut_val *iblock = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, iblock, "type", "image");
        yyjson_mut_obj_add_strcpy(doc, iblock, "data", err_img_b64);
        yyjson_mut_obj_add_strcpy(doc, iblock, "mimeType",
                                  (err_img_mime && err_img_mime[0]) ? err_img_mime : "image/jpeg");
        yyjson_mut_arr_append(content, iblock);
    }
    if (parsed) {
        yyjson_doc_free(parsed);
    }
    yyjson_mut_obj_add_val(doc, res, "content", content);
    yyjson_mut_obj_add_bool(doc, res, "isError", true);

    mcp_send_result(id_val, doc, res);
    yyjson_mut_doc_free(doc);
}

static void mcp_send_tool_ok(
    const McpState *st,
    yyjson_val *id_val,
    const char *text_summary,
    const char *opt_image_b64,
    const char *opt_image_mime,
    yyjson_mut_doc *doc,
    yyjson_mut_val *opt_structured
) {
    yyjson_mut_val *res = yyjson_mut_obj(doc);
    yyjson_mut_val *content = yyjson_mut_arr(doc);

    yyjson_mut_val *tblock = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, tblock, "type", "text");
    yyjson_mut_obj_add_strcpy(doc, tblock, "text", text_summary ? text_summary : "OK");
    yyjson_mut_arr_append(content, tblock);

    if (opt_image_b64 && opt_image_b64[0] != '\0') {
        yyjson_mut_val *iblock = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, iblock, "type", "image");
        yyjson_mut_obj_add_strcpy(doc, iblock, "data", opt_image_b64);
        yyjson_mut_obj_add_strcpy(doc, iblock, "mimeType",
                                  (opt_image_mime && opt_image_mime[0]) ? opt_image_mime : "image/jpeg");
        yyjson_mut_arr_append(content, iblock);
    }

    yyjson_mut_obj_add_val(doc, res, "content", content);
    if (st->use_structured && opt_structured) {
        yyjson_mut_obj_add_val(doc, res, "structuredContent", opt_structured);
    }
    yyjson_mut_obj_add_bool(doc, res, "isError", false);

    mcp_send_result(id_val, doc, res);
}

static bool resolve_mcp_target(
    const McpState *st,
    yyjson_val *args,
    FcGuiServerEntry *out_entry,
    char *err_buf,
    size_t err_cap
) {
    const char *sel = NULL;
    if (args && yyjson_is_obj(args)) {
        const char *t = yyjson_get_str(yyjson_obj_get(args, "target"));
        if (t && t[0] != '\0') {
            sel = t;
        }
    }
    if (!sel && st->default_target[0] != '\0') {
        sel = st->default_target;
    }
    return fc_gui_client_resolve_target(
        NULL,
        st->default_port,
        sel,
        NULL,
        NULL,
        NULL,
        out_entry,
        err_buf,
        err_cap
    );
}

/* =========================================================================
 * Tool Schema Builders (`tools/list`)
 * ========================================================================= */

static yyjson_mut_val *schema_prop(yyjson_mut_doc *doc, const char *type, const char *desc) {
    yyjson_mut_val *p = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, p, "type", type);
    if (desc) {
        yyjson_mut_obj_add_str(doc, p, "description", desc);
    }
    return p;
}

static yyjson_mut_val *schema_enum_prop(
    yyjson_mut_doc *doc,
    const char *desc,
    const char *const *vals,
    size_t count
) {
    yyjson_mut_val *p = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, p, "type", "string");
    if (desc) {
        yyjson_mut_obj_add_str(doc, p, "description", desc);
    }
    yyjson_mut_val *en = yyjson_mut_arr(doc);
    for (size_t i = 0u; i < count; i++) {
        yyjson_mut_arr_add_str(doc, en, vals[i]);
    }
    yyjson_mut_obj_add_val(doc, p, "enum", en);
    return p;
}

static yyjson_mut_val *schema_rect_prop(yyjson_mut_doc *doc, const char *desc) {
    yyjson_mut_val *p = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, p, "type", "object");
    if (desc) {
        yyjson_mut_obj_add_str(doc, p, "description", desc);
    }
    yyjson_mut_val *props = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_val(doc, props, "x", schema_prop(doc, "number", NULL));
    yyjson_mut_obj_add_val(doc, props, "y", schema_prop(doc, "number", NULL));
    yyjson_mut_obj_add_val(doc, props, "w", schema_prop(doc, "number", NULL));
    yyjson_mut_obj_add_val(doc, props, "h", schema_prop(doc, "number", NULL));
    yyjson_mut_obj_add_val(doc, p, "properties", props);
    yyjson_mut_val *req = yyjson_mut_arr(doc);
    yyjson_mut_arr_add_str(doc, req, "x");
    yyjson_mut_arr_add_str(doc, req, "y");
    yyjson_mut_arr_add_str(doc, req, "w");
    yyjson_mut_arr_add_str(doc, req, "h");
    yyjson_mut_obj_add_val(doc, p, "required", req);
    return p;
}

static yyjson_mut_val *schema_output_base(yyjson_mut_doc *doc) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, o, "type", "object");
    yyjson_mut_val *props = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_val(doc, props, "ok", schema_prop(doc, "boolean", NULL));
    yyjson_mut_obj_add_val(doc, o, "properties", props);
    yyjson_mut_obj_add_bool(doc, o, "additionalProperties", true);
    return o;
}

static yyjson_mut_val *add_tool_def(
    yyjson_mut_doc *doc,
    yyjson_mut_val *tools_arr,
    const char *name,
    const char *desc,
    bool read_only,
    bool destructive,
    bool idempotent,
    bool include_output_schema,
    yyjson_mut_val **out_props,
    yyjson_mut_val **out_input_schema
) {
    yyjson_mut_val *t = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, t, "name", name);
    yyjson_mut_obj_add_str(doc, t, "description", desc);

    yyjson_mut_val *in_schema = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, in_schema, "type", "object");
    yyjson_mut_val *props = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_val(doc, in_schema, "properties", props);
    yyjson_mut_obj_add_val(doc, t, "inputSchema", in_schema);

    if (include_output_schema) {
        yyjson_mut_obj_add_val(doc, t, "outputSchema", schema_output_base(doc));
    }

    yyjson_mut_val *ann = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, ann, "readOnlyHint", read_only);
    yyjson_mut_obj_add_bool(doc, ann, "destructiveHint", destructive);
    yyjson_mut_obj_add_bool(doc, ann, "idempotentHint", idempotent);
    yyjson_mut_obj_add_bool(doc, ann, "openWorldHint", false);
    yyjson_mut_obj_add_val(doc, t, "annotations", ann);

    yyjson_mut_arr_append(tools_arr, t);
    if (out_props) *out_props = props;
    if (out_input_schema) *out_input_schema = in_schema;
    return t;
}

static void handle_tools_list(const McpState *st, yyjson_val *id_val) {
    static const char *const k_img_fmts[] = { "jpeg", "png" };
    static const char *const k_ax_modes[] = { "interactive", "compact", "full" };
    static const char *const k_ax_fmts[] = { "compact", "json" };
    static const char *const k_spaces[] = { "host", "image", "norm" };
    static const char *const k_grid_spaces[] = { "image", "host" };
    static const char *const k_focus_pol[] = { "auto", "preserve", "require" };

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *result = yyjson_mut_obj(doc);
    yyjson_mut_val *tools = yyjson_mut_arr(doc);
    yyjson_mut_obj_add_val(doc, result, "tools", tools);

    yyjson_mut_val *props = NULL;
    yyjson_mut_val *in_schema = NULL;

    /* 1. gui_targets */
    (void)add_tool_def(doc, tools, "gui_targets",
                       "List discovered local and paired FastControl hosts and optionally probe status and permissions.",
                       true, false, true, st->use_structured, &props, &in_schema);
    yyjson_mut_obj_add_val(doc, props, "probe",
                           schema_prop(doc, "boolean", "Probe /api/gui/status on each host for live reachability and permissions."));

    /* 2. gui_windows */
    (void)add_tool_def(doc, tools, "gui_windows",
                       "List connected displays, onscreen windows, frontmost window, and blocking modals on a target host.",
                       true, false, true, st->use_structured, &props, &in_schema);
    yyjson_mut_obj_add_val(doc, props, "target",
                           schema_prop(doc, "string", "Optional host name or id from gui_targets (defaults to local)."));

    /* 3. gui_observe */
    (void)add_tool_def(doc, tools, "gui_observe",
                       "Single-RTT desktop observation returning a screenshot with optional Set-Of-Mark badges, grid, cursor, synchronized AX tree, native OS OCR, modals, and diff.",
                       true, false, true, st->use_structured, &props, &in_schema);
    yyjson_mut_obj_add_val(doc, props, "target", schema_prop(doc, "string", "Optional host name or id."));
    yyjson_mut_obj_add_val(doc, props, "windowId", schema_prop(doc, "integer", "Target window id (0 for frontmost window / primary display)."));
    yyjson_mut_obj_add_val(doc, props, "displayId", schema_prop(doc, "string", "Display id, 'primary', or 'all'."));
    yyjson_mut_obj_add_val(doc, props, "region", schema_rect_prop(doc, "Optional host-space crop rectangle {x,y,w,h}."));
    yyjson_mut_obj_add_val(doc, props, "includeScreenshot", schema_prop(doc, "boolean", "Include screenshot image (default true)."));
    yyjson_mut_obj_add_val(doc, props, "includeAx", schema_prop(doc, "boolean", "Include accessibility tree (default true)."));
    yyjson_mut_obj_add_val(doc, props, "includeOcr", schema_prop(doc, "boolean", "Run native OS OCR (Apple Vision / Windows.Media.Ocr) and include text lines."));
    yyjson_mut_obj_add_val(doc, props, "ocrFallback", schema_prop(doc, "boolean", "Automatically run native OS OCR if AX returns <= 3 interactive nodes."));
    yyjson_mut_obj_add_val(doc, props, "ocrAccurate", schema_prop(doc, "boolean", "Use high-accuracy OCR recognition mode (default fast)."));
    yyjson_mut_obj_add_val(doc, props, "ocrLang", schema_prop(doc, "string", "Optional BCP-47 OCR language hint (e.g. en-US)."));
    yyjson_mut_obj_add_val(doc, props, "axMode", schema_enum_prop(doc, "AX pruning mode.", k_ax_modes, 3u));
    yyjson_mut_obj_add_val(doc, props, "axFormat", schema_enum_prop(doc, "AX formatting.", k_ax_fmts, 2u));
    yyjson_mut_obj_add_val(doc, props, "maxDepth", schema_prop(doc, "integer", "Max AX depth (1..32, default 12)."));
    yyjson_mut_obj_add_val(doc, props, "maxNodes", schema_prop(doc, "integer", "Max AX nodes (1..1000, default 250)."));
    yyjson_mut_obj_add_val(doc, props, "format", schema_enum_prop(doc, "Image format.", k_img_fmts, 2u));
    yyjson_mut_obj_add_val(doc, props, "quality", schema_prop(doc, "integer", "JPEG quality 1..100 (default 82)."));
    yyjson_mut_obj_add_val(doc, props, "maxWidth", schema_prop(doc, "integer", "Max output image width (64..4096, default 1440)."));
    yyjson_mut_obj_add_val(doc, props, "maxHeight", schema_prop(doc, "integer", "Optional max output image height."));
    yyjson_mut_obj_add_val(doc, props, "grid", schema_prop(doc, "boolean", "Overlay coordinate ruler grid."));
    yyjson_mut_obj_add_val(doc, props, "gridStep", schema_prop(doc, "integer", "Optional grid spacing step."));
    yyjson_mut_obj_add_val(doc, props, "gridSpace", schema_enum_prop(doc, "Grid coordinate space.", k_grid_spaces, 2u));
    yyjson_mut_obj_add_val(doc, props, "som", schema_prop(doc, "boolean", "Draw Set-Of-Mark numbered badges synced to AX refs (default true)."));
    yyjson_mut_obj_add_val(doc, props, "cursor", schema_prop(doc, "boolean", "Draw cursor crosshair (default true)."));
    yyjson_mut_obj_add_val(doc, props, "sinceHash", schema_prop(doc, "string", "Prior frameHash to compute diff or skip unchanged image."));
    yyjson_mut_obj_add_val(doc, props, "skipImageIfUnchanged", schema_prop(doc, "boolean", "Omit image payload if unchanged from sinceHash."));
    yyjson_mut_obj_add_val(doc, props, "dhashThreshold", schema_prop(doc, "integer", "Perceptual hash change threshold (0..64, default 2)."));

    /* 4. gui_screenshot */
    (void)add_tool_def(doc, tools, "gui_screenshot",
                       "Capture a 1-shot JPEG or PNG screenshot of a display, window, host region, or zoomed AX ref without starting UDP streaming.",
                       true, false, true, st->use_structured, &props, &in_schema);
    yyjson_mut_obj_add_val(doc, props, "target", schema_prop(doc, "string", "Optional host name or id."));
    yyjson_mut_obj_add_val(doc, props, "windowId", schema_prop(doc, "integer", "Window id to capture."));
    yyjson_mut_obj_add_val(doc, props, "displayId", schema_prop(doc, "string", "Display id, 'primary', or 'all'."));
    yyjson_mut_obj_add_val(doc, props, "region", schema_rect_prop(doc, "Optional host-space crop region {x,y,w,h}."));
    yyjson_mut_obj_add_val(doc, props, "zoomRef", schema_prop(doc, "string", "Optional AX ref to auto-crop around (requires snapshotId)."));
    yyjson_mut_obj_add_val(doc, props, "snapshotId", schema_prop(doc, "string", "Snapshot id for zoomRef."));
    yyjson_mut_obj_add_val(doc, props, "pad", schema_prop(doc, "integer", "Padding in host units around zoomRef (default 24)."));
    yyjson_mut_obj_add_val(doc, props, "format", schema_enum_prop(doc, "Image format.", k_img_fmts, 2u));
    yyjson_mut_obj_add_val(doc, props, "quality", schema_prop(doc, "integer", "JPEG quality 1..100 (default 82)."));
    yyjson_mut_obj_add_val(doc, props, "maxWidth", schema_prop(doc, "integer", "Max output width (default 1440; native when region/zoomRef set)."));
    yyjson_mut_obj_add_val(doc, props, "maxHeight", schema_prop(doc, "integer", "Optional max output height."));
    yyjson_mut_obj_add_val(doc, props, "grid", schema_prop(doc, "boolean", "Overlay coordinate ruler grid."));
    yyjson_mut_obj_add_val(doc, props, "gridStep", schema_prop(doc, "integer", "Grid spacing step."));
    yyjson_mut_obj_add_val(doc, props, "gridSpace", schema_enum_prop(doc, "Grid coordinate space.", k_grid_spaces, 2u));
    yyjson_mut_obj_add_val(doc, props, "som", schema_prop(doc, "boolean", "Draw Set-Of-Mark badges synced to a new AX snapshot."));
    yyjson_mut_obj_add_val(doc, props, "cursor", schema_prop(doc, "boolean", "Draw cursor crosshair."));
    yyjson_mut_obj_add_val(doc, props, "sinceHash", schema_prop(doc, "string", "Conditional ETag / frameHash; returns unchanged on HTTP 304."));
    yyjson_mut_obj_add_val(doc, props, "ifChanged", schema_prop(doc, "boolean", "Skip returning image bytes when frame matches sinceHash."));
    yyjson_mut_obj_add_val(doc, props, "dhashThreshold", schema_prop(doc, "integer", "Perceptual hash change threshold (0..64)."));

    /* 5. gui_ax_tree */
    (void)add_tool_def(doc, tools, "gui_ax_tree",
                       "Fast zero-vision-token normalized accessibility tree snapshot with password redaction and semantic filtering.",
                       true, false, true, st->use_structured, &props, &in_schema);
    yyjson_mut_obj_add_val(doc, props, "target", schema_prop(doc, "string", "Optional host name or id."));
    yyjson_mut_obj_add_val(doc, props, "windowId", schema_prop(doc, "integer", "Target window id (0 for frontmost window)."));
    yyjson_mut_obj_add_val(doc, props, "mode", schema_enum_prop(doc, "Tree pruning mode.", k_ax_modes, 3u));
    yyjson_mut_obj_add_val(doc, props, "query", schema_prop(doc, "string", "Case-insensitive name substring filter."));
    yyjson_mut_obj_add_val(doc, props, "role", schema_prop(doc, "string", "Normalized role filter (e.g. button, textfield, menuitem)."));
    yyjson_mut_obj_add_val(doc, props, "identifier", schema_prop(doc, "string", "AXIdentifier or UIA AutomationId filter."));
    yyjson_mut_obj_add_val(doc, props, "maxDepth", schema_prop(doc, "integer", "Max traversal depth (1..32, default 12)."));
    yyjson_mut_obj_add_val(doc, props, "maxNodes", schema_prop(doc, "integer", "Max returned nodes (1..1000, default 250)."));
    yyjson_mut_obj_add_val(doc, props, "budgetMs", schema_prop(doc, "integer", "AX traversal time budget in ms (50..2500, default 400)."));
    yyjson_mut_obj_add_val(doc, props, "activateWebAx", schema_prop(doc, "boolean", "Enable Chromium/Electron accessibility (default true)."));
    yyjson_mut_obj_add_val(doc, props, "format", schema_enum_prop(doc, "Response format.", k_ax_fmts, 2u));

    /* 6. gui_act */
    (void)add_tool_def(doc, tools, "gui_act",
                       "Execute one desktop action or a compound steps[] workflow (click, double_click, right_click, hover, drag, scroll, type, set_value, key, focus_window, ax_action, clipboard_get, clipboard_set, sleep) with optional wait and post-action verification.",
                       false, true, false, st->use_structured, &props, &in_schema);
    yyjson_mut_obj_add_val(doc, props, "target", schema_prop(doc, "string", "Optional host name or id."));
    yyjson_mut_obj_add_val(doc, props, "action", schema_prop(doc, "string", "Single-step shorthand action kind."));
    yyjson_mut_obj_add_val(doc, props, "steps", schema_prop(doc, "array", "Ordered list of action step objects (up to 16)."));
    yyjson_mut_obj_add_val(doc, props, "snapshotId", schema_prop(doc, "string", "Snapshot id for ref or image-space coordinates."));
    yyjson_mut_obj_add_val(doc, props, "ref", schema_prop(doc, "string", "Target AX ref (e.g. e7)."));
    yyjson_mut_obj_add_val(doc, props, "windowId", schema_prop(doc, "integer", "Target window id."));
    yyjson_mut_obj_add_val(doc, props, "appName", schema_prop(doc, "string", "Target application name for focus_window."));
    yyjson_mut_obj_add_val(doc, props, "x", schema_prop(doc, "number", "X coordinate in selected space."));
    yyjson_mut_obj_add_val(doc, props, "y", schema_prop(doc, "number", "Y coordinate in selected space."));
    yyjson_mut_obj_add_val(doc, props, "toX", schema_prop(doc, "number", "Drag destination X."));
    yyjson_mut_obj_add_val(doc, props, "toY", schema_prop(doc, "number", "Drag destination Y."));
    yyjson_mut_obj_add_val(doc, props, "space", schema_enum_prop(doc, "Coordinate space.", k_spaces, 3u));
    yyjson_mut_obj_add_val(doc, props, "button", schema_prop(doc, "string", "Mouse button: left, right, or middle."));
    yyjson_mut_obj_add_val(doc, props, "clickCount", schema_prop(doc, "integer", "Click count (1..3)."));
    yyjson_mut_obj_add_val(doc, props, "modifiers", schema_prop(doc, "array", "Modifier names: primary, shift, ctrl, alt, opt, cmd."));
    yyjson_mut_obj_add_val(doc, props, "dx", schema_prop(doc, "integer", "Horizontal scroll delta in pixels."));
    yyjson_mut_obj_add_val(doc, props, "dy", schema_prop(doc, "integer", "Vertical scroll delta in pixels."));
    yyjson_mut_obj_add_val(doc, props, "durationMs", schema_prop(doc, "integer", "Drag or sleep duration in ms."));
    yyjson_mut_obj_add_val(doc, props, "mode", schema_prop(doc, "string", "Input mode: auto, ax, or hardware."));
    yyjson_mut_obj_add_val(doc, props, "method", schema_prop(doc, "string", "Text method: auto, paste, keystrokes, or ax_value."));
    yyjson_mut_obj_add_val(doc, props, "axAction", schema_prop(doc, "string", "Native AX action: press, toggle, select, expand, focus, show_menu."));
    yyjson_mut_obj_add_val(doc, props, "combo", schema_prop(doc, "string", "Key combo string (e.g. primary+s, shift+tab, enter)."));
    yyjson_mut_obj_add_val(doc, props, "key", schema_prop(doc, "string", "Alias for combo."));
    yyjson_mut_obj_add_val(doc, props, "text", schema_prop(doc, "string", "UTF-8 text for type/set_value/clipboard_set, OR target label text for click/double_click/right_click/hover (matches AX first, then native OS OCR) when ref and (x,y) are omitted."));
    yyjson_mut_obj_add_val(doc, props, "clearFirst", schema_prop(doc, "boolean", "Select-all and delete before typing."));
    yyjson_mut_obj_add_val(doc, props, "submit", schema_prop(doc, "boolean", "Press Enter after typing."));
    yyjson_mut_obj_add_val(doc, props, "sensitive", schema_prop(doc, "boolean", "Use concealed clipboard marker when pasting secrets."));
    yyjson_mut_obj_add_val(doc, props, "rebind", schema_prop(doc, "boolean", "Allow unique semantic ref rebinding (default true)."));
    yyjson_mut_obj_add_val(doc, props, "focusPolicy", schema_enum_prop(doc, "Window focus behavior.", k_focus_pol, 3u));
    yyjson_mut_obj_add_val(doc, props, "ignoreModal", schema_prop(doc, "boolean", "Bypass blocking modal guard."));
    yyjson_mut_obj_add_val(doc, props, "wait", schema_prop(doc, "object", "Post-action wait spec {settleMs, minScreenChangePct, axAppear, axDisappear, ocrAppear, timeoutMs}."));
    yyjson_mut_obj_add_val(doc, props, "return", schema_prop(doc, "object", "Post-action observation spec {ax, axFormat, screenshot, som, grid, maxWidth, format, quality}."));

    /* 7. gui_wait */
    (void)add_tool_def(doc, tools, "gui_wait",
                       "Wait for UI settle, visual screen change percentage, AX element appearance/disappearance, or native OS OCR text appearance, with optional post-wait observation.",
                       true, false, true, st->use_structured, &props, &in_schema);
    yyjson_mut_obj_add_val(doc, props, "target", schema_prop(doc, "string", "Optional host name or id."));
    yyjson_mut_obj_add_val(doc, props, "timeoutMs", schema_prop(doc, "integer", "Max wait time in ms (default 3000, max 15000)."));
    yyjson_mut_obj_add_val(doc, props, "settleMs", schema_prop(doc, "integer", "Quiet period in ms with no screen/AX churn."));
    yyjson_mut_obj_add_val(doc, props, "minScreenChangePct", schema_prop(doc, "number", "Wait until changed tile percentage reaches this threshold."));
    yyjson_mut_obj_add_val(doc, props, "axAppear", schema_prop(doc, "object", "AX condition {role, nameContains, identifier} to appear."));
    yyjson_mut_obj_add_val(doc, props, "axDisappear", schema_prop(doc, "object", "AX condition {role, nameContains, identifier} to disappear."));
    yyjson_mut_obj_add_val(doc, props, "ocrAppear", schema_prop(doc, "string", "Case-insensitive substring to wait for via live native OS OCR."));
    yyjson_mut_obj_add_val(doc, props, "windowId", schema_prop(doc, "integer", "Optional target window id."));
    yyjson_mut_obj_add_val(doc, props, "wait", schema_prop(doc, "object", "Optional nested wait specification object."));
    yyjson_mut_obj_add_val(doc, props, "return", schema_prop(doc, "object", "Optional post-wait return observation spec."));

    /* 8. gui_inspect_point */
    (void)add_tool_def(doc, tools, "gui_inspect_point",
                       "Hit-test the accessibility element at coordinates (x, y) in host, image, or norm space and optionally return a zoomed PNG crop.",
                       true, false, true, st->use_structured, &props, &in_schema);
    yyjson_mut_obj_add_val(doc, props, "target", schema_prop(doc, "string", "Optional host name or id."));
    yyjson_mut_obj_add_val(doc, props, "x", schema_prop(doc, "number", "X coordinate."));
    yyjson_mut_obj_add_val(doc, props, "y", schema_prop(doc, "number", "Y coordinate."));
    yyjson_mut_obj_add_val(doc, props, "space", schema_enum_prop(doc, "Coordinate space.", k_spaces, 3u));
    yyjson_mut_obj_add_val(doc, props, "snapshotId", schema_prop(doc, "string", "Snapshot id required when space is image or norm."));
    yyjson_mut_obj_add_val(doc, props, "crop", schema_prop(doc, "boolean", "Return zoomed PNG crop image around point."));
    yyjson_mut_obj_add_val(doc, props, "pad", schema_prop(doc, "integer", "Crop padding in host units (default 48)."));
    yyjson_mut_val *req = yyjson_mut_arr(doc);
    yyjson_mut_arr_add_str(doc, req, "x");
    yyjson_mut_arr_add_str(doc, req, "y");
    yyjson_mut_obj_add_val(doc, in_schema, "required", req);

    /* 9. gui_ocr */
    (void)add_tool_def(doc, tools, "gui_ocr",
                       "Run zero-dependency native OS OCR (Apple Vision on macOS, Windows.Media.Ocr on Windows) on a window, display, or host region with password-app fail-closed redaction.",
                       true, false, true, st->use_structured, &props, &in_schema);
    yyjson_mut_obj_add_val(doc, props, "target", schema_prop(doc, "string", "Optional host name or id."));
    yyjson_mut_obj_add_val(doc, props, "windowId", schema_prop(doc, "integer", "Optional window id to capture and recognize."));
    yyjson_mut_obj_add_val(doc, props, "displayId", schema_prop(doc, "string", "Optional display id, 'primary', or 'all'."));
    yyjson_mut_obj_add_val(doc, props, "region", schema_rect_prop(doc, "Optional host-space crop rectangle {x,y,w,h}."));
    yyjson_mut_obj_add_val(doc, props, "accurate", schema_prop(doc, "boolean", "Use accurate recognition mode (default false for fast mode)."));
    yyjson_mut_obj_add_val(doc, props, "lang", schema_prop(doc, "string", "Optional BCP-47 language hint (e.g. en-US)."));
    yyjson_mut_obj_add_val(doc, props, "query", schema_prop(doc, "string", "Optional case-insensitive substring filter for returned OCR lines."));

    mcp_send_result(id_val, doc, result);
    yyjson_mut_doc_free(doc);
}

/* =========================================================================
 * Tool Implementations (`tools/call`)
 * ========================================================================= */

static void tool_gui_targets(const McpState *st, yyjson_val *id_val, yyjson_val *args) {
    bool probe = false;
    if (args && yyjson_is_obj(args)) {
        probe = yyjson_get_bool(yyjson_obj_get(args, "probe"));
    }

    FcGuiServerEntry entries[32];
    size_t count = fc_gui_client_discover_servers(NULL, st->default_port, entries, 32u);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }

    yyjson_mut_val *structured = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, structured, "ok", true);
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    yyjson_mut_obj_add_val(doc, structured, "targets", arr);

    StrBuf summary;
    strbuf_init(&summary);
    (void)strbuf_append_str(&summary, "Discovered FastControl Hosts:\n");

    for (size_t i = 0u; i < count; i++) {
        yyjson_mut_val *obj = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, obj, "id", entries[i].id);
        yyjson_mut_obj_add_strcpy(doc, obj, "name", entries[i].name);
        yyjson_mut_obj_add_strcpy(doc, obj, "url", entries[i].url);
        yyjson_mut_val *alts = yyjson_mut_arr(doc);
        for (size_t a = 0u; a < entries[i].alt_count; a++) {
            yyjson_mut_arr_add_strcpy(doc, alts, entries[i].alts[a]);
        }
        yyjson_mut_obj_add_val(doc, obj, "alts", alts);
        yyjson_mut_obj_add_bool(doc, obj, "pinned", entries[i].pin[0] != '\0');
        yyjson_mut_obj_add_bool(doc, obj, "local", entries[i].is_local);
        yyjson_mut_obj_add_bool(doc, obj, "hasToken", entries[i].token[0] != '\0');

        char line[512];
        if (probe) {
            FcGuiHttpResp resp;
            memset(&resp, 0, sizeof(resp));
            char err_buf[FC_GUI_ERR_CAP];
            err_buf[0] = '\0';
            FcGuiStatus rst = fc_gui_client_request(
                &entries[i], "GET", "/api/gui/status", NULL, NULL, NULL, 0u,
                FC_MCP_PROBE_TIMEOUT_MS, false, &resp, err_buf, sizeof(err_buf)
            );
            bool reachable = (rst == FC_GUI_OK && resp.status == 200);
            yyjson_mut_obj_add_bool(doc, obj, "reachable", reachable);
            if (reachable && resp.body && resp.body_len > 0u) {
                yyjson_doc *pdoc = yyjson_read((const char *)resp.body, resp.body_len, 0);
                if (pdoc) {
                    yyjson_mut_val *ps = yyjson_val_mut_copy(doc, yyjson_doc_get_root(pdoc));
                    if (ps) {
                        yyjson_mut_obj_add_val(doc, obj, "status", ps);
                    }
                    yyjson_doc_free(pdoc);
                }
            } else {
                yyjson_mut_obj_add_strcpy(doc, obj, "probeError",
                                          err_buf[0] ? err_buf : "Host unreachable");
            }
            (void)snprintf(line, sizeof(line), "- %s (%s) %s [%s%s] reachable=%s\n",
                           entries[i].name, entries[i].id, entries[i].url,
                           entries[i].is_local ? "local" : "remote",
                           entries[i].pin[0] ? ",pinned" : "",
                           reachable ? "yes" : "no");
            fc_gui_http_resp_free(&resp);
        } else {
            (void)snprintf(line, sizeof(line), "- %s (%s) %s [%s%s]\n",
                           entries[i].name, entries[i].id, entries[i].url,
                           entries[i].is_local ? "local" : "remote",
                           entries[i].pin[0] ? ",pinned" : "");
        }
        (void)strbuf_append_str(&summary, line);
        yyjson_mut_arr_append(arr, obj);
    }

    mcp_send_tool_ok(st, id_val, summary.data ? summary.data : "No targets found",
                     NULL, NULL, doc, structured);
    strbuf_free(&summary);
    yyjson_mut_doc_free(doc);
}

static void tool_gui_windows(const McpState *st, yyjson_val *id_val, yyjson_val *args) {
    FcGuiServerEntry target;
    char err_buf[FC_GUI_ERR_CAP];
    err_buf[0] = '\0';
    if (!resolve_mcp_target(st, args, &target, err_buf, sizeof(err_buf))) {
        mcp_send_tool_error(st, id_val, "target_not_found", err_buf, 0, NULL, 0u);
        return;
    }

    FcGuiHttpResp wresp;
    memset(&wresp, 0, sizeof(wresp));
    FcGuiStatus wst = fc_gui_client_request(
        &target, "GET", "/api/gui/windows", NULL, NULL, NULL, 0u,
        FC_MCP_DEFAULT_TIMEOUT_MS, false, &wresp, err_buf, sizeof(err_buf)
    );
    if (wst != FC_GUI_OK) {
        mcp_send_tool_error(st, id_val, wst == FC_GUI_ERR_TIMEOUT ? "timeout" : "transport_error",
                            err_buf, 0, NULL, 0u);
        fc_gui_http_resp_free(&wresp);
        return;
    }
    if (wresp.status != 200) {
        mcp_send_tool_error(st, id_val, "http_error", "GET /api/gui/windows failed",
                            wresp.status, wresp.body, wresp.body_len);
        fc_gui_http_resp_free(&wresp);
        return;
    }

    FcGuiHttpResp dresp;
    memset(&dresp, 0, sizeof(dresp));
    FcGuiStatus dst = fc_gui_client_request(
        &target, "GET", "/api/gui/displays", NULL, NULL, NULL, 0u,
        FC_MCP_DEFAULT_TIMEOUT_MS, false, &dresp, err_buf, sizeof(err_buf)
    );

    yyjson_doc *wdoc = (wresp.body && wresp.body_len > 0u)
        ? yyjson_read((const char *)wresp.body, wresp.body_len, 0) : NULL;
    yyjson_doc *ddoc = (dst == FC_GUI_OK && dresp.status == 200 && dresp.body && dresp.body_len > 0u)
        ? yyjson_read((const char *)dresp.body, dresp.body_len, 0) : NULL;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        if (wdoc) yyjson_doc_free(wdoc);
        if (ddoc) yyjson_doc_free(ddoc);
        fc_gui_http_resp_free(&wresp);
        fc_gui_http_resp_free(&dresp);
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }

    yyjson_mut_val *structured = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, structured, "ok", true);
    yyjson_mut_obj_add_strcpy(doc, structured, "target", target.name);

    StrBuf summary;
    strbuf_init(&summary);
    char hdr[256];
    (void)snprintf(hdr, sizeof(hdr), "Host: %s (%s)\n", target.name, target.url);
    (void)strbuf_append_str(&summary, hdr);

    if (ddoc) {
        yyjson_val *dr = yyjson_doc_get_root(ddoc);
        const char *cs = yyjson_get_str(yyjson_obj_get(dr, "coordSpace"));
        if (cs) yyjson_mut_obj_add_strcpy(doc, structured, "coordSpace", cs);
        yyjson_val *vb = yyjson_obj_get(dr, "virtualBounds");
        if (vb) yyjson_mut_obj_add_val(doc, structured, "virtualBounds", yyjson_val_mut_copy(doc, vb));
        yyjson_val *disps = yyjson_obj_get(dr, "displays");
        if (disps && yyjson_is_arr(disps)) {
            yyjson_mut_obj_add_val(doc, structured, "displays", yyjson_val_mut_copy(doc, disps));
            (void)strbuf_append_str(&summary, "Displays:\n");
            size_t idx = 0u, max_i = 0u;
            yyjson_val *d = NULL;
            yyjson_arr_foreach(disps, idx, max_i, d) {
                yyjson_val *b = yyjson_obj_get(d, "bounds");
                const char *dn = yyjson_get_str(yyjson_obj_get(d, "name"));
                char dl[256];
                (void)snprintf(dl, sizeof(dl), "  [%llu] %s (%.0f,%.0f %.0fx%.0f) scale=%.2f%s\n",
                               (unsigned long long)yyjson_get_uint(yyjson_obj_get(d, "displayId")),
                               dn ? dn : "Display",
                               b ? yyjson_get_num(yyjson_obj_get(b, "x")) : 0.0,
                               b ? yyjson_get_num(yyjson_obj_get(b, "y")) : 0.0,
                               b ? yyjson_get_num(yyjson_obj_get(b, "w")) : 0.0,
                               b ? yyjson_get_num(yyjson_obj_get(b, "h")) : 0.0,
                               yyjson_get_num(yyjson_obj_get(d, "dpiScale")),
                               yyjson_get_bool(yyjson_obj_get(d, "primary")) ? " [primary]" : "");
                (void)strbuf_append_str(&summary, dl);
            }
        }
    }

    if (wdoc) {
        yyjson_val *wr = yyjson_doc_get_root(wdoc);
        yyjson_mut_obj_add_uint(doc, structured, "activeWindowId",
                                yyjson_get_uint(yyjson_obj_get(wr, "activeWindowId")));
        yyjson_mut_obj_add_sint(doc, structured, "activePid",
                                yyjson_get_sint(yyjson_obj_get(wr, "activePid")));
        yyjson_val *wins = yyjson_obj_get(wr, "windows");
        if (wins && yyjson_is_arr(wins)) {
            yyjson_mut_obj_add_val(doc, structured, "windows", yyjson_val_mut_copy(doc, wins));
            (void)strbuf_append_str(&summary, "Windows:\n");
            size_t idx = 0u, max_i = 0u;
            yyjson_val *w = NULL;
            yyjson_arr_foreach(wins, idx, max_i, w) {
                yyjson_val *b = yyjson_obj_get(w, "bounds");
                const char *app = yyjson_get_str(yyjson_obj_get(w, "appName"));
                const char *title = yyjson_get_str(yyjson_obj_get(w, "title"));
                char wl[384];
                (void)snprintf(wl, sizeof(wl), "  %c [%llu] %s \"%s\" (%.0f,%.0f %.0fx%.0f)\n",
                               yyjson_get_bool(yyjson_obj_get(w, "focused")) ? '*' : ' ',
                               (unsigned long long)yyjson_get_uint(yyjson_obj_get(w, "windowId")),
                               app ? app : "",
                               title ? title : "",
                               b ? yyjson_get_num(yyjson_obj_get(b, "x")) : 0.0,
                               b ? yyjson_get_num(yyjson_obj_get(b, "y")) : 0.0,
                               b ? yyjson_get_num(yyjson_obj_get(b, "w")) : 0.0,
                               b ? yyjson_get_num(yyjson_obj_get(b, "h")) : 0.0);
                (void)strbuf_append_str(&summary, wl);
            }
        }
        yyjson_val *modals = yyjson_obj_get(wr, "modals");
        if (modals && yyjson_is_arr(modals)) {
            yyjson_mut_obj_add_val(doc, structured, "modals", yyjson_val_mut_copy(doc, modals));
            if (yyjson_arr_size(modals) > 0u) {
                char ml[64];
                (void)snprintf(ml, sizeof(ml), "Active Modals: %zu\n", yyjson_arr_size(modals));
                (void)strbuf_append_str(&summary, ml);
            }
        }
    }

    mcp_send_tool_ok(st, id_val, summary.data, NULL, NULL, doc, structured);
    strbuf_free(&summary);
    yyjson_mut_doc_free(doc);
    if (wdoc) yyjson_doc_free(wdoc);
    if (ddoc) yyjson_doc_free(ddoc);
    fc_gui_http_resp_free(&wresp);
    fc_gui_http_resp_free(&dresp);
}

static void append_ocr_summary_from_json(StrBuf *sb, yyjson_val *ocr_obj) {
    if (!sb || !ocr_obj || !yyjson_is_obj(ocr_obj)) {
        return;
    }
    const char *engine = yyjson_get_str(yyjson_obj_get(ocr_obj, "engine"));
    uint64_t elapsed = yyjson_get_uint(yyjson_obj_get(ocr_obj, "elapsedMs"));
    uint64_t count = yyjson_get_uint(yyjson_obj_get(ocr_obj, "count"));
    yyjson_val *lines = yyjson_obj_get(ocr_obj, "lines");
    if (count == 0u && lines && yyjson_is_arr(lines)) {
        count = (uint64_t)yyjson_arr_size(lines);
    }
    char hdr[192];
    (void)snprintf(hdr, sizeof(hdr), "OCR: engine=%s elapsed=%llums count=%llu\n",
                   (engine && engine[0]) ? engine : "unknown",
                   (unsigned long long)elapsed,
                   (unsigned long long)count);
    (void)strbuf_append_str(sb, hdr);
    if (lines && yyjson_is_arr(lines)) {
        size_t idx = 0u, max_i = 0u;
        yyjson_val *ln = NULL;
        yyjson_arr_foreach(lines, idx, max_i, ln) {
            uint64_t lid = yyjson_get_uint(yyjson_obj_get(ln, "id"));
            const char *txt = yyjson_get_str(yyjson_obj_get(ln, "text"));
            double conf = yyjson_get_num(yyjson_obj_get(ln, "confidence"));
            yyjson_val *b = yyjson_obj_get(ln, "bounds");
            char lbuf[512];
            (void)snprintf(lbuf, sizeof(lbuf), "  [%llu] \"%s\" (%.0f,%.0f %.0fx%.0f) conf=%.2f\n",
                           (unsigned long long)(lid > 0u ? lid : (uint64_t)(idx + 1u)),
                           txt ? txt : "",
                           b ? yyjson_get_num(yyjson_obj_get(b, "x")) : 0.0,
                           b ? yyjson_get_num(yyjson_obj_get(b, "y")) : 0.0,
                           b ? yyjson_get_num(yyjson_obj_get(b, "w")) : 0.0,
                           b ? yyjson_get_num(yyjson_obj_get(b, "h")) : 0.0,
                           conf);
            (void)strbuf_append_str(sb, lbuf);
        }
    }
}

static void append_multimodal_summary_from_json(StrBuf *sb, yyjson_val *r, const char *label) {
    const char *sid = yyjson_get_str(yyjson_obj_get(r, "snapshotId"));
    const char *fhash = yyjson_get_str(yyjson_obj_get(r, "frameHash"));
    const char *dh = yyjson_get_str(yyjson_obj_get(r, "dhash"));
    char line[384];
    (void)snprintf(line, sizeof(line), "%s snapshot=%s", label, (sid && sid[0]) ? sid : "-");
    (void)strbuf_append_str(sb, line);
    if (fhash && fhash[0]) {
        (void)snprintf(line, sizeof(line), " hash=%s", fhash);
        (void)strbuf_append_str(sb, line);
    }
    if (dh && dh[0]) {
        (void)snprintf(line, sizeof(line), " dhash=%s", dh);
        (void)strbuf_append_str(sb, line);
    }
    yyjson_val *tr = yyjson_obj_get(r, "transform");
    if (tr && yyjson_is_obj(tr)) {
        (void)snprintf(line, sizeof(line), " img=%llux%llu origin=(%.0f,%.0f) src=%.0fx%.0f",
                       (unsigned long long)yyjson_get_uint(yyjson_obj_get(tr, "imageW")),
                       (unsigned long long)yyjson_get_uint(yyjson_obj_get(tr, "imageH")),
                       yyjson_get_num(yyjson_obj_get(tr, "originX")),
                       yyjson_get_num(yyjson_obj_get(tr, "originY")),
                       yyjson_get_num(yyjson_obj_get(tr, "sourceW")),
                       yyjson_get_num(yyjson_obj_get(tr, "sourceH")));
        (void)strbuf_append_str(sb, line);
    }
    yyjson_val *diff = yyjson_obj_get(r, "diff");
    if (diff && yyjson_is_obj(diff) && yyjson_get_bool(yyjson_obj_get(diff, "compared"))) {
        (void)snprintf(line, sizeof(line), " changed=%s(%.1f%%)",
                       yyjson_get_bool(yyjson_obj_get(diff, "changed")) ? "yes" : "no",
                       yyjson_get_num(yyjson_obj_get(diff, "changedPct")));
        (void)strbuf_append_str(sb, line);
    }
    (void)strbuf_append_str(sb, "\n");

    yyjson_val *aw = yyjson_obj_get(r, "activeWindow");
    if (aw && yyjson_is_obj(aw)) {
        const char *app = yyjson_get_str(yyjson_obj_get(aw, "appName"));
        const char *title = yyjson_get_str(yyjson_obj_get(aw, "title"));
        (void)snprintf(line, sizeof(line), "Window: [%llu] %s \"%s\"\n",
                       (unsigned long long)yyjson_get_uint(yyjson_obj_get(aw, "windowId")),
                       app ? app : "",
                       title ? title : "");
        (void)strbuf_append_str(sb, line);
    }

    yyjson_val *modals = yyjson_obj_get(r, "modals");
    if (modals && yyjson_is_arr(modals) && yyjson_arr_size(modals) > 0u) {
        (void)snprintf(line, sizeof(line), "Modals Detected: %zu\n", yyjson_arr_size(modals));
        (void)strbuf_append_str(sb, line);
    }

    yyjson_val *results = yyjson_obj_get(r, "results");
    if (results && yyjson_is_arr(results)) {
        size_t idx = 0u, max_i = 0u;
        yyjson_val *step = NULL;
        yyjson_arr_foreach(results, idx, max_i, step) {
            const char *m = yyjson_get_str(yyjson_obj_get(step, "methodUsed"));
            const char *det = yyjson_get_str(yyjson_obj_get(step, "detail"));
            const char *txt = yyjson_get_str(yyjson_obj_get(step, "clipboardText"));
            if (!txt) {
                txt = yyjson_get_str(yyjson_obj_get(step, "text"));
            }
            (void)snprintf(line, sizeof(line), "Step %zu: ok=%s method=%s%s%s\n",
                           idx,
                           yyjson_get_bool(yyjson_obj_get(step, "ok")) ? "true" : "false",
                           m ? m : "-",
                           (det && det[0]) ? " detail=" : "",
                           (det && det[0]) ? det : "");
            (void)strbuf_append_str(sb, line);
            if (txt && txt[0]) {
                (void)strbuf_append_str(sb, "Clipboard: ");
                (void)strbuf_append_str(sb, txt);
                (void)strbuf_append_str(sb, "\n");
            }
        }
    }

    const char *clip = yyjson_get_str(yyjson_obj_get(r, "clipboard"));
    if (clip && clip[0]) {
        (void)strbuf_append_str(sb, "Clipboard: ");
        (void)strbuf_append_str(sb, clip);
        (void)strbuf_append_str(sb, "\n");
    }

    yyjson_val *ax = yyjson_obj_get(r, "ax");
    if (ax && yyjson_is_obj(ax)) {
        const char *compact = yyjson_get_str(yyjson_obj_get(ax, "compactText"));
        if (compact && compact[0]) {
            (void)strbuf_append_str(sb, compact);
            if (compact[strlen(compact) - 1u] != '\n') {
                (void)strbuf_append_str(sb, "\n");
            }
        }
    }

    yyjson_val *ocr = yyjson_obj_get(r, "ocr");
    if (ocr && yyjson_is_obj(ocr)) {
        append_ocr_summary_from_json(sb, ocr);
    }
}

static void send_json_endpoint_multimodal(
    const McpState *st,
    yyjson_val *id_val,
    const FcGuiHttpResp *resp,
    const char *label
) {
    yyjson_doc *rdoc = (resp->body && resp->body_len > 0u)
        ? yyjson_read((const char *)resp->body, resp->body_len, 0)
        : NULL;
    if (!rdoc) {
        mcp_send_tool_error(st, id_val, "invalid_response", "Host returned non-JSON response",
                            resp->status, resp->body, resp->body_len);
        return;
    }

    yyjson_val *r = yyjson_doc_get_root(rdoc);
    const char *img_b64 = NULL;
    const char *img_mime = NULL;
    yyjson_val *img = yyjson_obj_get(r, "image");
    if (img && yyjson_is_obj(img) && !yyjson_get_bool(yyjson_obj_get(img, "omitted"))) {
        img_b64 = yyjson_get_str(yyjson_obj_get(img, "base64"));
        img_mime = yyjson_get_str(yyjson_obj_get(img, "mimeType"));
    }

    StrBuf summary;
    strbuf_init(&summary);
    append_multimodal_summary_from_json(&summary, r, label);

    yyjson_mut_doc *out_doc = yyjson_mut_doc_new(NULL);
    if (out_doc) {
        yyjson_mut_val *structured = st->use_structured ? copy_structured_without_base64(out_doc, r) : NULL;
        mcp_send_tool_ok(st, id_val, summary.data ? summary.data : "OK",
                         img_b64, img_mime, out_doc, structured);
        yyjson_mut_doc_free(out_doc);
    }
    strbuf_free(&summary);
    yyjson_doc_free(rdoc);
}

static void tool_gui_observe(const McpState *st, yyjson_val *id_val, yyjson_val *args) {
    FcGuiServerEntry target;
    char err_buf[FC_GUI_ERR_CAP];
    err_buf[0] = '\0';
    if (!resolve_mcp_target(st, args, &target, err_buf, sizeof(err_buf))) {
        mcp_send_tool_error(st, id_val, "target_not_found", err_buf, 0, NULL, 0u);
        return;
    }

    yyjson_mut_doc *req_doc = yyjson_mut_doc_new(NULL);
    if (!req_doc) {
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }
    yyjson_mut_val *req_root = (args && yyjson_is_obj(args))
        ? yyjson_val_mut_copy(req_doc, args)
        : yyjson_mut_obj(req_doc);
    yyjson_mut_doc_set_root(req_doc, req_root);
    yyjson_mut_obj_remove_key(req_root, "target");

    if (!yyjson_mut_obj_get(req_root, "includeScreenshot")) {
        yyjson_mut_obj_add_bool(req_doc, req_root, "includeScreenshot", true);
    }
    if (!yyjson_mut_obj_get(req_root, "includeAx")) {
        yyjson_mut_obj_add_bool(req_doc, req_root, "includeAx", true);
    }
    if (!yyjson_mut_obj_get(req_root, "axFormat")) {
        yyjson_mut_obj_add_str(req_doc, req_root, "axFormat", "compact");
    }
    if (!yyjson_mut_obj_get(req_root, "som")) {
        yyjson_mut_obj_add_bool(req_doc, req_root, "som", true);
    }
    if (!yyjson_mut_obj_get(req_root, "cursor")) {
        yyjson_mut_obj_add_bool(req_doc, req_root, "cursor", true);
    }

    size_t req_len = 0u;
    char *req_json = yyjson_mut_to_str(req_doc, &req_len);
    yyjson_mut_doc_free(req_doc);
    if (!req_json) {
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    FcGuiStatus rst = fc_gui_client_request(
        &target, "POST", "/api/gui/observe", "application/json", NULL,
        (const uint8_t *)req_json, req_len, FC_MCP_DEFAULT_TIMEOUT_MS,
        false, &resp, err_buf, sizeof(err_buf)
    );
    free(req_json);

    if (rst != FC_GUI_OK) {
        mcp_send_tool_error(st, id_val, rst == FC_GUI_ERR_TIMEOUT ? "timeout" : "transport_error",
                            err_buf, 0, NULL, 0u);
        fc_gui_http_resp_free(&resp);
        return;
    }
    if (resp.status != 200) {
        mcp_send_tool_error(st, id_val, "http_error", "POST /api/gui/observe failed",
                            resp.status, resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return;
    }

    send_json_endpoint_multimodal(st, id_val, &resp, "Observe");
    fc_gui_http_resp_free(&resp);
}

static void tool_gui_screenshot(const McpState *st, yyjson_val *id_val, yyjson_val *args) {
    FcGuiServerEntry target;
    char err_buf[FC_GUI_ERR_CAP];
    err_buf[0] = '\0';
    if (!resolve_mcp_target(st, args, &target, err_buf, sizeof(err_buf))) {
        mcp_send_tool_error(st, id_val, "target_not_found", err_buf, 0, NULL, 0u);
        return;
    }

    StrBuf path;
    strbuf_init(&path);
    bool qok = strbuf_append_str(&path, "/api/gui/screenshot");
    char if_none_match[96];
    if_none_match[0] = '\0';

    if (args && yyjson_is_obj(args)) {
        yyjson_val *v = NULL;
        if (qok && (v = yyjson_obj_get(args, "format")) && yyjson_is_str(v))
            qok = mcp_query_append_kv(&path, "format", yyjson_get_str(v));
        if (qok && (v = yyjson_obj_get(args, "quality")) && yyjson_is_num(v))
            qok = mcp_query_append_u64(&path, "quality", yyjson_get_uint(v));
        if (qok && (v = yyjson_obj_get(args, "maxWidth")) && yyjson_is_num(v))
            qok = mcp_query_append_u64(&path, "maxWidth", yyjson_get_uint(v));
        if (qok && (v = yyjson_obj_get(args, "maxHeight")) && yyjson_is_num(v))
            qok = mcp_query_append_u64(&path, "maxHeight", yyjson_get_uint(v));
        if (qok && (v = yyjson_obj_get(args, "windowId")) && yyjson_is_num(v) && yyjson_get_uint(v) > 0u)
            qok = mcp_query_append_u64(&path, "windowId", yyjson_get_uint(v));
        if (qok && (v = yyjson_obj_get(args, "displayId"))) {
            if (yyjson_is_str(v)) qok = mcp_query_append_kv(&path, "displayId", yyjson_get_str(v));
            else if (yyjson_is_num(v)) qok = mcp_query_append_u64(&path, "displayId", yyjson_get_uint(v));
        }
        if (qok && (v = yyjson_obj_get(args, "region"))) {
            if (yyjson_is_str(v)) {
                qok = mcp_query_append_kv(&path, "region", yyjson_get_str(v));
            } else if (yyjson_is_obj(v)) {
                char rbuf[160];
                (void)snprintf(rbuf, sizeof(rbuf), "%.6g,%.6g,%.6g,%.6g",
                               yyjson_get_num(yyjson_obj_get(v, "x")),
                               yyjson_get_num(yyjson_obj_get(v, "y")),
                               yyjson_get_num(yyjson_obj_get(v, "w")),
                               yyjson_get_num(yyjson_obj_get(v, "h")));
                qok = mcp_query_append_kv(&path, "region", rbuf);
            }
        }
        if (qok && (v = yyjson_obj_get(args, "zoomRef")) && yyjson_is_str(v))
            qok = mcp_query_append_kv(&path, "zoomRef", yyjson_get_str(v));
        if (qok && (v = yyjson_obj_get(args, "snapshotId")) && yyjson_is_str(v))
            qok = mcp_query_append_kv(&path, "snapshotId", yyjson_get_str(v));
        if (qok && (v = yyjson_obj_get(args, "pad")) && yyjson_is_num(v))
            qok = mcp_query_append_u64(&path, "pad", yyjson_get_uint(v));
        if (qok && yyjson_get_bool(yyjson_obj_get(args, "grid")))
            qok = mcp_query_append_kv(&path, "grid", "1");
        if (qok && (v = yyjson_obj_get(args, "gridStep")) && yyjson_is_num(v))
            qok = mcp_query_append_u64(&path, "gridStep", yyjson_get_uint(v));
        if (qok && (v = yyjson_obj_get(args, "gridSpace")) && yyjson_is_str(v))
            qok = mcp_query_append_kv(&path, "gridSpace", yyjson_get_str(v));
        if (qok && yyjson_get_bool(yyjson_obj_get(args, "som")))
            qok = mcp_query_append_kv(&path, "som", "1");
        if (qok && yyjson_get_bool(yyjson_obj_get(args, "cursor")))
            qok = mcp_query_append_kv(&path, "cursor", "1");
        if (qok && yyjson_get_bool(yyjson_obj_get(args, "ifChanged")))
            qok = mcp_query_append_kv(&path, "ifChanged", "1");
        if (qok && (v = yyjson_obj_get(args, "sinceHash")) && yyjson_is_str(v)) {
            const char *sh = yyjson_get_str(v);
            if (sh && sh[0] != '\0') {
                qok = mcp_query_append_kv(&path, "sinceHash", sh) &&
                      mcp_query_append_kv(&path, "ifChanged", "1");
                if (sh[0] == '"') {
                    (void)snprintf(if_none_match, sizeof(if_none_match), "%s", sh);
                } else {
                    (void)snprintf(if_none_match, sizeof(if_none_match), "\"%s\"", sh);
                }
            }
        }
        if (qok && (v = yyjson_obj_get(args, "dhashThreshold")) && yyjson_is_num(v))
            qok = mcp_query_append_u64(&path, "dhashThreshold", yyjson_get_uint(v));
    }
    if (!qok) {
        strbuf_free(&path);
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    FcGuiStatus rst = fc_gui_client_request(
        &target, "GET", path.data, NULL,
        if_none_match[0] ? if_none_match : NULL,
        NULL, 0u, FC_MCP_DEFAULT_TIMEOUT_MS,
        false, &resp, err_buf, sizeof(err_buf)
    );
    strbuf_free(&path);

    if (rst != FC_GUI_OK) {
        mcp_send_tool_error(st, id_val, rst == FC_GUI_ERR_TIMEOUT ? "timeout" : "transport_error",
                            err_buf, 0, NULL, 0u);
        fc_gui_http_resp_free(&resp);
        return;
    }

    if (resp.status == 304) {
        yyjson_mut_doc *out_doc = yyjson_mut_doc_new(NULL);
        if (out_doc) {
            yyjson_mut_val *s = yyjson_mut_obj(out_doc);
            yyjson_mut_obj_add_bool(out_doc, s, "ok", true);
            yyjson_mut_obj_add_bool(out_doc, s, "unchanged", true);
            yyjson_mut_obj_add_strcpy(out_doc, s, "etag", resp.etag);
            yyjson_mut_obj_add_strcpy(out_doc, s, "frameHash", resp.header_frame_hash);
            yyjson_mut_obj_add_strcpy(out_doc, s, "dhash", resp.header_dhash);
            yyjson_mut_obj_add_real(out_doc, s, "changedPct", resp.header_changed_pct);
            char txt[256];
            (void)snprintf(txt, sizeof(txt),
                           "Screenshot unchanged (304 Not Modified) hash=%s dhash=%s",
                           resp.header_frame_hash, resp.header_dhash);
            mcp_send_tool_ok(st, id_val, txt, NULL, NULL, out_doc, s);
            yyjson_mut_doc_free(out_doc);
        }
        fc_gui_http_resp_free(&resp);
        return;
    }

    if (resp.status != 200) {
        mcp_send_tool_error(st, id_val, "http_error", "GET /api/gui/screenshot failed",
                            resp.status, resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return;
    }

    size_t b64_len = 0u;
    char *b64 = mcp_base64_encode(resp.body, resp.body_len, &b64_len);
    if (!b64) {
        fc_gui_http_resp_free(&resp);
        mcp_send_error(id_val, -32603, "Out of memory encoding screenshot");
        return;
    }

    yyjson_mut_doc *out_doc = yyjson_mut_doc_new(NULL);
    if (out_doc) {
        yyjson_mut_val *s = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_bool(out_doc, s, "ok", true);
        yyjson_mut_obj_add_bool(out_doc, s, "unchanged", false);
        yyjson_mut_obj_add_strcpy(out_doc, s, "mimeType",
                                  resp.content_type[0] ? resp.content_type : "image/jpeg");
        yyjson_mut_obj_add_uint(out_doc, s, "bytes", (uint64_t)resp.body_len);
        yyjson_mut_obj_add_strcpy(out_doc, s, "etag", resp.etag);
        yyjson_mut_obj_add_strcpy(out_doc, s, "snapshotId", resp.header_snapshot_id);
        yyjson_mut_obj_add_strcpy(out_doc, s, "frameHash", resp.header_frame_hash);
        yyjson_mut_obj_add_strcpy(out_doc, s, "dhash", resp.header_dhash);
        yyjson_mut_obj_add_real(out_doc, s, "changedPct", resp.header_changed_pct);
        yyjson_mut_val *tr = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_real(out_doc, tr, "originX", resp.header_transform.origin_x);
        yyjson_mut_obj_add_real(out_doc, tr, "originY", resp.header_transform.origin_y);
        yyjson_mut_obj_add_real(out_doc, tr, "sourceW", resp.header_transform.source_w);
        yyjson_mut_obj_add_real(out_doc, tr, "sourceH", resp.header_transform.source_h);
        yyjson_mut_obj_add_uint(out_doc, tr, "imageW", resp.header_transform.image_w);
        yyjson_mut_obj_add_uint(out_doc, tr, "imageH", resp.header_transform.image_h);
        yyjson_mut_obj_add_real(out_doc, tr, "dpiScale", resp.header_transform.dpi_scale);
        yyjson_mut_obj_add_uint(out_doc, tr, "windowId", resp.header_transform.window_id);
        yyjson_mut_obj_add_uint(out_doc, tr, "displayId", resp.header_transform.display_id);
        yyjson_mut_obj_add_val(out_doc, s, "transform", tr);

        char txt[384];
        (void)snprintf(txt, sizeof(txt),
                       "Screenshot %ux%u (%zu bytes) snapshot=%s hash=%s dhash=%s origin=(%.0f,%.0f) src=%.0fx%.0f",
                       resp.header_transform.image_w,
                       resp.header_transform.image_h,
                       resp.body_len,
                       resp.header_snapshot_id[0] ? resp.header_snapshot_id : "-",
                       resp.header_frame_hash[0] ? resp.header_frame_hash : "-",
                       resp.header_dhash[0] ? resp.header_dhash : "-",
                       resp.header_transform.origin_x,
                       resp.header_transform.origin_y,
                       resp.header_transform.source_w,
                       resp.header_transform.source_h);
        mcp_send_tool_ok(st, id_val, txt, b64,
                         resp.content_type[0] ? resp.content_type : "image/jpeg",
                         out_doc, s);
        yyjson_mut_doc_free(out_doc);
    }

    free(b64);
    fc_gui_http_resp_free(&resp);
}

static void tool_gui_ax_tree(const McpState *st, yyjson_val *id_val, yyjson_val *args) {
    FcGuiServerEntry target;
    char err_buf[FC_GUI_ERR_CAP];
    err_buf[0] = '\0';
    if (!resolve_mcp_target(st, args, &target, err_buf, sizeof(err_buf))) {
        mcp_send_tool_error(st, id_val, "target_not_found", err_buf, 0, NULL, 0u);
        return;
    }

    StrBuf path;
    strbuf_init(&path);
    bool qok = strbuf_append_str(&path, "/api/gui/ax");
    bool has_format = false;
    if (args && yyjson_is_obj(args)) {
        yyjson_val *v = NULL;
        if (qok && (v = yyjson_obj_get(args, "windowId")) && yyjson_is_num(v) && yyjson_get_uint(v) > 0u)
            qok = mcp_query_append_u64(&path, "windowId", yyjson_get_uint(v));
        if (qok && (v = yyjson_obj_get(args, "pid")) && yyjson_is_num(v) && yyjson_get_sint(v) > 0)
            qok = mcp_query_append_u64(&path, "pid", (uint64_t)yyjson_get_sint(v));
        if (qok && (v = yyjson_obj_get(args, "mode")) && yyjson_is_str(v))
            qok = mcp_query_append_kv(&path, "mode", yyjson_get_str(v));
        if (qok && (v = yyjson_obj_get(args, "query")) && yyjson_is_str(v))
            qok = mcp_query_append_kv(&path, "query", yyjson_get_str(v));
        if (qok && (v = yyjson_obj_get(args, "role")) && yyjson_is_str(v))
            qok = mcp_query_append_kv(&path, "role", yyjson_get_str(v));
        if (qok && (v = yyjson_obj_get(args, "identifier")) && yyjson_is_str(v))
            qok = mcp_query_append_kv(&path, "identifier", yyjson_get_str(v));
        if (qok && (v = yyjson_obj_get(args, "maxDepth")) && yyjson_is_num(v))
            qok = mcp_query_append_u64(&path, "depth", yyjson_get_uint(v));
        if (qok && (v = yyjson_obj_get(args, "maxNodes")) && yyjson_is_num(v))
            qok = mcp_query_append_u64(&path, "maxNodes", yyjson_get_uint(v));
        if (qok && (v = yyjson_obj_get(args, "budgetMs")) && yyjson_is_num(v))
            qok = mcp_query_append_u64(&path, "budgetMs", yyjson_get_uint(v));
        if (qok && (v = yyjson_obj_get(args, "activateWebAx")) && yyjson_is_bool(v))
            qok = mcp_query_append_kv(&path, "activateWebAx", yyjson_get_bool(v) ? "1" : "0");
        if (qok && (v = yyjson_obj_get(args, "includeOffscreen")) && yyjson_is_bool(v))
            qok = mcp_query_append_kv(&path, "includeOffscreen", yyjson_get_bool(v) ? "1" : "0");
        if (qok && (v = yyjson_obj_get(args, "format")) && yyjson_is_str(v)) {
            qok = mcp_query_append_kv(&path, "format", yyjson_get_str(v));
            has_format = true;
        }
    }
    if (qok && !has_format) {
        qok = mcp_query_append_kv(&path, "format", "compact");
    }
    if (!qok) {
        strbuf_free(&path);
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    FcGuiStatus rst = fc_gui_client_request(
        &target, "GET", path.data, NULL, NULL, NULL, 0u,
        FC_MCP_DEFAULT_TIMEOUT_MS, false, &resp, err_buf, sizeof(err_buf)
    );
    strbuf_free(&path);

    if (rst != FC_GUI_OK) {
        mcp_send_tool_error(st, id_val, rst == FC_GUI_ERR_TIMEOUT ? "timeout" : "transport_error",
                            err_buf, 0, NULL, 0u);
        fc_gui_http_resp_free(&resp);
        return;
    }
    if (resp.status != 200) {
        mcp_send_tool_error(st, id_val, "http_error", "GET /api/gui/ax failed",
                            resp.status, resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return;
    }

    yyjson_doc *rdoc = (resp.body && resp.body_len > 0u)
        ? yyjson_read((const char *)resp.body, resp.body_len, 0) : NULL;
    if (!rdoc) {
        mcp_send_tool_error(st, id_val, "invalid_response", "Host returned invalid JSON",
                            resp.status, resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return;
    }

    yyjson_val *r = yyjson_doc_get_root(rdoc);
    StrBuf summary;
    strbuf_init(&summary);
    const char *sid = yyjson_get_str(yyjson_obj_get(r, "snapshotId"));
    const char *app = yyjson_get_str(yyjson_obj_get(r, "appName"));
    const char *title = yyjson_get_str(yyjson_obj_get(r, "windowTitle"));
    char hdr[384];
    (void)snprintf(hdr, sizeof(hdr), "AX Snapshot: %s Window: [%llu] %s \"%s\"\n",
                   sid ? sid : "-",
                   (unsigned long long)yyjson_get_uint(yyjson_obj_get(r, "windowId")),
                   app ? app : "",
                   title ? title : "");
    (void)strbuf_append_str(&summary, hdr);
    const char *compact = yyjson_get_str(yyjson_obj_get(r, "compactText"));
    if (compact && compact[0] != '\0') {
        (void)strbuf_append_str(&summary, compact);
    } else if (resp.body && resp.body_len > 0u) {
        (void)strbuf_append(&summary, resp.body, resp.body_len);
    }

    yyjson_mut_doc *out_doc = yyjson_mut_doc_new(NULL);
    if (out_doc) {
        yyjson_mut_val *structured = st->use_structured ? yyjson_val_mut_copy(out_doc, r) : NULL;
        mcp_send_tool_ok(st, id_val, summary.data, NULL, NULL, out_doc, structured);
        yyjson_mut_doc_free(out_doc);
    }

    strbuf_free(&summary);
    yyjson_doc_free(rdoc);
    fc_gui_http_resp_free(&resp);
}

static void tool_gui_act(const McpState *st, yyjson_val *id_val, yyjson_val *args) {
    if (!args || !yyjson_is_obj(args)) {
        mcp_send_tool_error(st, id_val, "invalid_argument", "gui_act requires an arguments object", 0, NULL, 0u);
        return;
    }

    FcGuiServerEntry target;
    char err_buf[FC_GUI_ERR_CAP];
    err_buf[0] = '\0';
    if (!resolve_mcp_target(st, args, &target, err_buf, sizeof(err_buf))) {
        mcp_send_tool_error(st, id_val, "target_not_found", err_buf, 0, NULL, 0u);
        return;
    }

    uint32_t timeout_ms = FC_MCP_DEFAULT_TIMEOUT_MS;
    yyjson_val *wait_v = yyjson_obj_get(args, "wait");
    if (wait_v && yyjson_is_obj(wait_v)) {
        uint64_t wt = yyjson_get_uint(yyjson_obj_get(wait_v, "timeoutMs"));
        if (wt > 0u && wt + 5000u > timeout_ms) {
            timeout_ms = (uint32_t)(wt + 5000u);
        }
    }

    yyjson_mut_doc *req_doc = yyjson_mut_doc_new(NULL);
    if (!req_doc) {
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }
    yyjson_mut_val *req_root = yyjson_val_mut_copy(req_doc, args);
    yyjson_mut_doc_set_root(req_doc, req_root);
    yyjson_mut_obj_remove_key(req_root, "target");

    /* Normalize keyCombo alias to combo for top-level shorthand and steps[]. */
    yyjson_mut_val *top_kc = yyjson_mut_obj_get(req_root, "keyCombo");
    if (top_kc && yyjson_mut_is_str(top_kc) && !yyjson_mut_obj_get(req_root, "combo") &&
        !yyjson_mut_obj_get(req_root, "key")) {
        yyjson_mut_obj_add_strcpy(req_doc, req_root, "combo", yyjson_mut_get_str(top_kc));
    }
    yyjson_mut_val *msteps = yyjson_mut_obj_get(req_root, "steps");
    if (msteps && yyjson_mut_is_arr(msteps)) {
        size_t sidx = 0u, smax = 0u;
        yyjson_mut_val *mstep = NULL;
        yyjson_mut_arr_foreach(msteps, sidx, smax, mstep) {
            if (!yyjson_mut_is_obj(mstep)) continue;
            yyjson_mut_val *skc = yyjson_mut_obj_get(mstep, "keyCombo");
            if (skc && yyjson_mut_is_str(skc) && !yyjson_mut_obj_get(mstep, "combo") &&
                !yyjson_mut_obj_get(mstep, "key")) {
                yyjson_mut_obj_add_strcpy(req_doc, mstep, "combo", yyjson_mut_get_str(skc));
            }
        }
    }

    size_t req_len = 0u;
    char *req_json = yyjson_mut_to_str(req_doc, &req_len);
    yyjson_mut_doc_free(req_doc);
    if (!req_json) {
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    FcGuiStatus rst = fc_gui_client_request(
        &target, "POST", "/api/gui/act", "application/json", NULL,
        (const uint8_t *)req_json, req_len, timeout_ms,
        false, &resp, err_buf, sizeof(err_buf)
    );
    free(req_json);

    if (rst != FC_GUI_OK) {
        mcp_send_tool_error(st, id_val, rst == FC_GUI_ERR_TIMEOUT ? "timeout" : "transport_error",
                            err_buf, 0, NULL, 0u);
        fc_gui_http_resp_free(&resp);
        return;
    }
    if (resp.status != 200) {
        mcp_send_tool_error(st, id_val, "http_error", "POST /api/gui/act failed",
                            resp.status, resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return;
    }

    send_json_endpoint_multimodal(st, id_val, &resp, "Act");
    fc_gui_http_resp_free(&resp);
}

static void tool_gui_wait(const McpState *st, yyjson_val *id_val, yyjson_val *args) {
    FcGuiServerEntry target;
    char err_buf[FC_GUI_ERR_CAP];
    err_buf[0] = '\0';
    if (!resolve_mcp_target(st, args, &target, err_buf, sizeof(err_buf))) {
        mcp_send_tool_error(st, id_val, "target_not_found", err_buf, 0, NULL, 0u);
        return;
    }

    yyjson_mut_doc *req_doc = yyjson_mut_doc_new(NULL);
    if (!req_doc) {
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }
    yyjson_mut_val *req_root = yyjson_mut_obj(req_doc);
    yyjson_mut_doc_set_root(req_doc, req_root);

    uint32_t wait_timeout = 3000u;
    if (args && yyjson_is_obj(args)) {
        yyjson_val *nested_wait = yyjson_obj_get(args, "wait");
        yyjson_mut_val *wobj = (nested_wait && yyjson_is_obj(nested_wait))
            ? yyjson_val_mut_copy(req_doc, nested_wait)
            : yyjson_mut_obj(req_doc);

        yyjson_val *v = NULL;
        if ((v = yyjson_obj_get(args, "timeoutMs")) && yyjson_is_num(v)) {
            uint64_t wt = yyjson_get_uint(v);
            yyjson_mut_obj_add_uint(req_doc, wobj, "timeoutMs", wt);
            wait_timeout = (uint32_t)wt;
        } else if (nested_wait && yyjson_is_obj(nested_wait)) {
            uint64_t wt = yyjson_get_uint(yyjson_obj_get(nested_wait, "timeoutMs"));
            if (wt > 0u) wait_timeout = (uint32_t)wt;
        }
        if ((v = yyjson_obj_get(args, "settleMs")) && yyjson_is_num(v)) {
            yyjson_mut_obj_add_uint(req_doc, wobj, "settleMs", yyjson_get_uint(v));
        }
        if ((v = yyjson_obj_get(args, "minScreenChangePct")) && yyjson_is_num(v)) {
            yyjson_mut_obj_add_real(req_doc, wobj, "minScreenChangePct", yyjson_get_num(v));
        }
        if ((v = yyjson_obj_get(args, "windowId")) && yyjson_is_num(v)) {
            yyjson_mut_obj_add_uint(req_doc, wobj, "windowId", yyjson_get_uint(v));
        }
        if ((v = yyjson_obj_get(args, "axAppear"))) {
            if (yyjson_is_str(v)) {
                yyjson_mut_val *aa = yyjson_mut_obj(req_doc);
                yyjson_mut_obj_add_strcpy(req_doc, aa, "nameContains", yyjson_get_str(v));
                yyjson_mut_obj_add_val(req_doc, wobj, "axAppear", aa);
            } else if (yyjson_is_obj(v)) {
                yyjson_mut_obj_add_val(req_doc, wobj, "axAppear", yyjson_val_mut_copy(req_doc, v));
            }
        }
        if ((v = yyjson_obj_get(args, "axDisappear"))) {
            if (yyjson_is_str(v)) {
                yyjson_mut_val *ad = yyjson_mut_obj(req_doc);
                yyjson_mut_obj_add_strcpy(req_doc, ad, "nameContains", yyjson_get_str(v));
                yyjson_mut_obj_add_val(req_doc, wobj, "axDisappear", ad);
            } else if (yyjson_is_obj(v)) {
                yyjson_mut_obj_add_val(req_doc, wobj, "axDisappear", yyjson_val_mut_copy(req_doc, v));
            }
        }
        if ((v = yyjson_obj_get(args, "ocrAppear")) && yyjson_is_str(v)) {
            yyjson_mut_obj_add_strcpy(req_doc, wobj, "ocrAppear", yyjson_get_str(v));
        }
        yyjson_mut_obj_add_val(req_doc, req_root, "wait", wobj);

        yyjson_val *ret = yyjson_obj_get(args, "return");
        if (ret && yyjson_is_obj(ret)) {
            yyjson_mut_obj_add_val(req_doc, req_root, "return", yyjson_val_mut_copy(req_doc, ret));
        }
    }

    uint32_t http_to = FC_MCP_DEFAULT_TIMEOUT_MS;
    if (wait_timeout + 5000u > http_to) {
        http_to = wait_timeout + 5000u;
    }

    size_t req_len = 0u;
    char *req_json = yyjson_mut_to_str(req_doc, &req_len);
    yyjson_mut_doc_free(req_doc);
    if (!req_json) {
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    FcGuiStatus rst = fc_gui_client_request(
        &target, "POST", "/api/gui/wait", "application/json", NULL,
        (const uint8_t *)req_json, req_len, http_to,
        false, &resp, err_buf, sizeof(err_buf)
    );
    free(req_json);

    if (rst != FC_GUI_OK) {
        mcp_send_tool_error(st, id_val, rst == FC_GUI_ERR_TIMEOUT ? "timeout" : "transport_error",
                            err_buf, 0, NULL, 0u);
        fc_gui_http_resp_free(&resp);
        return;
    }
    if (resp.status != 200) {
        mcp_send_tool_error(st, id_val, resp.status == 504 ? "timeout" : "http_error",
                            "POST /api/gui/wait failed",
                            resp.status, resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return;
    }

    send_json_endpoint_multimodal(st, id_val, &resp, "Wait");
    fc_gui_http_resp_free(&resp);
}

static void tool_gui_inspect_point(const McpState *st, yyjson_val *id_val, yyjson_val *args) {
    if (!args || !yyjson_is_obj(args)) {
        mcp_send_tool_error(st, id_val, "invalid_argument", "gui_inspect_point requires x and y", 0, NULL, 0u);
        return;
    }
    yyjson_val *vx = yyjson_obj_get(args, "x");
    yyjson_val *vy = yyjson_obj_get(args, "y");
    if (!vx || !vy || !yyjson_is_num(vx) || !yyjson_is_num(vy)) {
        mcp_send_tool_error(st, id_val, "invalid_argument", "gui_inspect_point requires numeric x and y", 0, NULL, 0u);
        return;
    }

    FcGuiServerEntry target;
    char err_buf[FC_GUI_ERR_CAP];
    err_buf[0] = '\0';
    if (!resolve_mcp_target(st, args, &target, err_buf, sizeof(err_buf))) {
        mcp_send_tool_error(st, id_val, "target_not_found", err_buf, 0, NULL, 0u);
        return;
    }

    StrBuf path;
    strbuf_init(&path);
    bool qok = strbuf_append_str(&path, "/api/gui/inspect") &&
               mcp_query_append_double(&path, "x", yyjson_get_num(vx)) &&
               mcp_query_append_double(&path, "y", yyjson_get_num(vy));
    yyjson_val *v = NULL;
    if (qok && (v = yyjson_obj_get(args, "space")) && yyjson_is_str(v))
        qok = mcp_query_append_kv(&path, "space", yyjson_get_str(v));
    if (qok && (v = yyjson_obj_get(args, "snapshotId")) && yyjson_is_str(v))
        qok = mcp_query_append_kv(&path, "snapshotId", yyjson_get_str(v));
    if (qok && yyjson_get_bool(yyjson_obj_get(args, "crop")))
        qok = mcp_query_append_kv(&path, "crop", "1");
    if (qok && (v = yyjson_obj_get(args, "pad")) && yyjson_is_num(v))
        qok = mcp_query_append_u64(&path, "pad", yyjson_get_uint(v));
    if (!qok) {
        strbuf_free(&path);
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    FcGuiStatus rst = fc_gui_client_request(
        &target, "GET", path.data, NULL, NULL, NULL, 0u,
        FC_MCP_DEFAULT_TIMEOUT_MS, false, &resp, err_buf, sizeof(err_buf)
    );
    strbuf_free(&path);

    if (rst != FC_GUI_OK) {
        mcp_send_tool_error(st, id_val, rst == FC_GUI_ERR_TIMEOUT ? "timeout" : "transport_error",
                            err_buf, 0, NULL, 0u);
        fc_gui_http_resp_free(&resp);
        return;
    }
    if (resp.status != 200) {
        mcp_send_tool_error(st, id_val, "http_error", "GET /api/gui/inspect failed",
                            resp.status, resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return;
    }

    yyjson_doc *rdoc = (resp.body && resp.body_len > 0u)
        ? yyjson_read((const char *)resp.body, resp.body_len, 0) : NULL;
    if (!rdoc) {
        mcp_send_tool_error(st, id_val, "invalid_response", "Host returned invalid JSON",
                            resp.status, resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return;
    }

    yyjson_val *r = yyjson_doc_get_root(rdoc);
    const char *crop_b64 = yyjson_get_str(yyjson_obj_get(r, "cropImageBase64"));
    const char *crop_mime = yyjson_get_str(yyjson_obj_get(r, "cropMimeType"));
    yyjson_val *hp = yyjson_obj_get(r, "hostPoint");
    yyjson_val *node = yyjson_obj_get(r, "node");
    const char *role = node ? yyjson_get_str(yyjson_obj_get(node, "role")) : NULL;
    const char *name = node ? yyjson_get_str(yyjson_obj_get(node, "name")) : NULL;
    const char *ident = node ? yyjson_get_str(yyjson_obj_get(node, "identifier")) : NULL;

    char summary[512];
    (void)snprintf(summary, sizeof(summary),
                   "Inspect Point (%.1f, %.1f) Window: %llu Role: %s Name: \"%s\" Id: %s",
                   hp ? yyjson_get_num(yyjson_obj_get(hp, "x")) : yyjson_get_num(vx),
                   hp ? yyjson_get_num(yyjson_obj_get(hp, "y")) : yyjson_get_num(vy),
                   (unsigned long long)yyjson_get_uint(yyjson_obj_get(r, "windowId")),
                   role ? role : "unknown",
                   name ? name : "",
                   (ident && ident[0]) ? ident : "-");

    yyjson_mut_doc *out_doc = yyjson_mut_doc_new(NULL);
    if (out_doc) {
        yyjson_mut_val *structured = st->use_structured ? copy_structured_without_base64(out_doc, r) : NULL;
        mcp_send_tool_ok(st, id_val, summary, crop_b64,
                         (crop_mime && crop_mime[0]) ? crop_mime : "image/png",
                         out_doc, structured);
        yyjson_mut_doc_free(out_doc);
    }

    yyjson_doc_free(rdoc);
    fc_gui_http_resp_free(&resp);
}

static void tool_gui_ocr(const McpState *st, yyjson_val *id_val, yyjson_val *args) {
    FcGuiServerEntry target;
    char err_buf[FC_GUI_ERR_CAP];
    err_buf[0] = '\0';
    if (!resolve_mcp_target(st, args, &target, err_buf, sizeof(err_buf))) {
        mcp_send_tool_error(st, id_val, "target_not_found", err_buf, 0, NULL, 0u);
        return;
    }

    StrBuf path;
    strbuf_init(&path);
    bool qok = strbuf_append_str(&path, "/api/gui/ocr");
    if (args && yyjson_is_obj(args)) {
        yyjson_val *v = NULL;
        if (qok && (v = yyjson_obj_get(args, "windowId")) && yyjson_is_num(v) && yyjson_get_uint(v) > 0u)
            qok = mcp_query_append_u64(&path, "windowId", yyjson_get_uint(v));
        if (qok && (v = yyjson_obj_get(args, "displayId"))) {
            if (yyjson_is_str(v)) qok = mcp_query_append_kv(&path, "displayId", yyjson_get_str(v));
            else if (yyjson_is_num(v)) qok = mcp_query_append_u64(&path, "displayId", yyjson_get_uint(v));
        }
        if (qok && (v = yyjson_obj_get(args, "region"))) {
            if (yyjson_is_str(v)) {
                qok = mcp_query_append_kv(&path, "region", yyjson_get_str(v));
            } else if (yyjson_is_obj(v)) {
                char rbuf[160];
                (void)snprintf(rbuf, sizeof(rbuf), "%.6g,%.6g,%.6g,%.6g",
                               yyjson_get_num(yyjson_obj_get(v, "x")),
                               yyjson_get_num(yyjson_obj_get(v, "y")),
                               yyjson_get_num(yyjson_obj_get(v, "w")),
                               yyjson_get_num(yyjson_obj_get(v, "h")));
                qok = mcp_query_append_kv(&path, "region", rbuf);
            }
        }
        if (qok && yyjson_get_bool(yyjson_obj_get(args, "accurate")))
            qok = mcp_query_append_kv(&path, "accurate", "1");
        if (qok && (v = yyjson_obj_get(args, "lang")) && yyjson_is_str(v))
            qok = mcp_query_append_kv(&path, "lang", yyjson_get_str(v));
        if (qok && (v = yyjson_obj_get(args, "query")) && yyjson_is_str(v))
            qok = mcp_query_append_kv(&path, "query", yyjson_get_str(v));
    }
    if (!qok) {
        strbuf_free(&path);
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }

    FcGuiHttpResp resp;
    memset(&resp, 0, sizeof(resp));
    FcGuiStatus rst = fc_gui_client_request(
        &target, "GET", path.data, NULL, NULL, NULL, 0u,
        FC_MCP_DEFAULT_TIMEOUT_MS, false, &resp, err_buf, sizeof(err_buf)
    );
    strbuf_free(&path);

    if (rst != FC_GUI_OK) {
        mcp_send_tool_error(st, id_val, rst == FC_GUI_ERR_TIMEOUT ? "timeout" : "transport_error",
                            err_buf, 0, NULL, 0u);
        fc_gui_http_resp_free(&resp);
        return;
    }
    if (resp.status != 200) {
        mcp_send_tool_error(st, id_val, "http_error", "GET /api/gui/ocr failed",
                            resp.status, resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return;
    }

    yyjson_doc *rdoc = (resp.body && resp.body_len > 0u)
        ? yyjson_read((const char *)resp.body, resp.body_len, 0) : NULL;
    if (!rdoc) {
        mcp_send_tool_error(st, id_val, "invalid_response", "Host returned invalid JSON",
                            resp.status, resp.body, resp.body_len);
        fc_gui_http_resp_free(&resp);
        return;
    }

    yyjson_val *r = yyjson_doc_get_root(rdoc);
    yyjson_val *ocr_obj = yyjson_obj_get(r, "ocr");
    StrBuf summary;
    strbuf_init(&summary);
    append_ocr_summary_from_json(&summary, (ocr_obj && yyjson_is_obj(ocr_obj)) ? ocr_obj : r);

    yyjson_mut_doc *out_doc = yyjson_mut_doc_new(NULL);
    if (out_doc) {
        yyjson_mut_val *structured = st->use_structured ? yyjson_val_mut_copy(out_doc, r) : NULL;
        mcp_send_tool_ok(st, id_val, summary.data ? summary.data : "OCR complete",
                         NULL, NULL, out_doc, structured);
        yyjson_mut_doc_free(out_doc);
    }

    strbuf_free(&summary);
    yyjson_doc_free(rdoc);
    fc_gui_http_resp_free(&resp);
}

/* =========================================================================
 * JSON-RPC Dispatch & Stdio Framing Loop
 * ========================================================================= */

static void handle_initialize(McpState *st, yyjson_val *id_val, yyjson_val *params) {
    const char *req_ver = NULL;
    if (params && yyjson_is_obj(params)) {
        req_ver = yyjson_get_str(yyjson_obj_get(params, "protocolVersion"));
    }

    if (req_ver && strcmp(req_ver, "2024-11-05") == 0) {
        (void)snprintf(st->protocol_version, sizeof(st->protocol_version), "2024-11-05");
        st->use_structured = false;
    } else if (req_ver && strcmp(req_ver, "2025-03-26") == 0) {
        (void)snprintf(st->protocol_version, sizeof(st->protocol_version), "2025-03-26");
        st->use_structured = false;
    } else {
        (void)snprintf(st->protocol_version, sizeof(st->protocol_version), "2025-06-18");
        st->use_structured = true;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        mcp_send_error(id_val, -32603, "Out of memory");
        return;
    }
    yyjson_mut_val *res = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, res, "protocolVersion", st->protocol_version);

    yyjson_mut_val *caps = yyjson_mut_obj(doc);
    yyjson_mut_val *tools_cap = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, tools_cap, "listChanged", false);
    yyjson_mut_obj_add_val(doc, caps, "tools", tools_cap);
    yyjson_mut_obj_add_val(doc, res, "capabilities", caps);

    yyjson_mut_val *sinfo = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, sinfo, "name", "fastcontrol");
    yyjson_mut_obj_add_str(doc, sinfo, "version", FC_MCP_SERVER_VERSION);
    yyjson_mut_obj_add_val(doc, res, "serverInfo", sinfo);

    mcp_send_result(id_val, doc, res);
    yyjson_mut_doc_free(doc);
}

static void handle_tools_call(const McpState *st, yyjson_val *id_val, yyjson_val *params) {
    if (!params || !yyjson_is_obj(params)) {
        mcp_send_error(id_val, -32602, "tools/call requires params object");
        return;
    }
    const char *name = yyjson_get_str(yyjson_obj_get(params, "name"));
    if (!name || name[0] == '\0') {
        mcp_send_error(id_val, -32602, "tools/call requires string params.name");
        return;
    }
    yyjson_val *args = yyjson_obj_get(params, "arguments");
    if (args && !yyjson_is_obj(args) && !yyjson_is_null(args)) {
        mcp_send_error(id_val, -32602, "tools/call params.arguments must be an object");
        return;
    }

    if (strcmp(name, "gui_targets") == 0) {
        tool_gui_targets(st, id_val, args);
    } else if (strcmp(name, "gui_windows") == 0) {
        tool_gui_windows(st, id_val, args);
    } else if (strcmp(name, "gui_observe") == 0) {
        tool_gui_observe(st, id_val, args);
    } else if (strcmp(name, "gui_screenshot") == 0) {
        tool_gui_screenshot(st, id_val, args);
    } else if (strcmp(name, "gui_ax_tree") == 0) {
        tool_gui_ax_tree(st, id_val, args);
    } else if (strcmp(name, "gui_act") == 0) {
        tool_gui_act(st, id_val, args);
    } else if (strcmp(name, "gui_wait") == 0) {
        tool_gui_wait(st, id_val, args);
    } else if (strcmp(name, "gui_inspect_point") == 0) {
        tool_gui_inspect_point(st, id_val, args);
    } else if (strcmp(name, "gui_ocr") == 0) {
        tool_gui_ocr(st, id_val, args);
    } else {
        mcp_send_error(id_val, -32602, "Unknown tool name");
    }
}

static void handle_jsonrpc_line(McpState *st, const char *line, size_t len) {
    yyjson_doc *doc = yyjson_read(line, len, 0);
    if (!doc) {
        mcp_send_error(NULL, -32700, "Parse error");
        return;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        mcp_send_error(NULL, -32600, "Invalid Request");
        return;
    }

    yyjson_val *id_val = yyjson_obj_get(root, "id");
    bool is_notification = (id_val == NULL);
    const char *method = yyjson_get_str(yyjson_obj_get(root, "method"));
    yyjson_val *params = yyjson_obj_get(root, "params");

    if (!method || method[0] == '\0') {
        if (!is_notification) {
            mcp_send_error(id_val, -32600, "Invalid Request: missing method");
        }
        yyjson_doc_free(doc);
        return;
    }

    if (strcmp(method, "notifications/initialized") == 0) {
        st->initialized = true;
    } else if (strcmp(method, "notifications/cancelled") == 0) {
        /* Acknowledged silently per JSON-RPC 2.0 notification rules. */
    } else if (strcmp(method, "initialize") == 0) {
        if (!is_notification) {
            handle_initialize(st, id_val, params);
        }
    } else if (strcmp(method, "ping") == 0) {
        if (!is_notification) {
            yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
            if (pdoc) {
                mcp_send_result(id_val, pdoc, yyjson_mut_obj(pdoc));
                yyjson_mut_doc_free(pdoc);
            }
        }
    } else if (strcmp(method, "tools/list") == 0) {
        if (!is_notification) {
            handle_tools_list(st, id_val);
        }
    } else if (strcmp(method, "tools/call") == 0) {
        if (!is_notification) {
            handle_tools_call(st, id_val, params);
        }
    } else {
        if (!is_notification) {
            mcp_send_error(id_val, -32601, "Method not found");
        }
    }

    yyjson_doc_free(doc);
}

/* Read one newline-delimited JSON-RPC frame from stdin (returns false on EOF). */
static bool read_stdin_line(StrBuf *line, bool *out_too_large) {
    *out_too_large = false;
    line->len = 0u;
    if (line->data) {
        line->data[0] = '\0';
    }
    int ch = EOF;
    bool got_any = false;
    while ((ch = fgetc(stdin)) != EOF) {
        got_any = true;
        if (ch == '\n') {
            break;
        }
        if (ch == '\r') {
            continue;
        }
        if (line->len >= FC_MCP_MAX_LINE_BYTES) {
            *out_too_large = true;
            /* Drain rest of oversized line until newline or EOF. */
            while ((ch = fgetc(stdin)) != EOF && ch != '\n') {
            }
            return true;
        }
        char c = (char)ch;
        if (!strbuf_append(line, &c, 1u)) {
            *out_too_large = true;
            return true;
        }
    }
    return got_any;
}

static void print_mcp_usage(void) {
    fputs(
        "FastControl MCP Stdio Server\n"
        "\n"
        "Usage:\n"
        "  fastcontrol mcp [--target <name|id>] [--port <int>]\n"
        "\n"
        "Serves newline-delimited JSON-RPC 2.0 over stdin/stdout.\n"
        "All HTTPS targets strictly enforce SPKI SHA-256 certificate pinning.\n",
        stderr
    );
    fflush(stderr);
}

int fc_mcp_main(int argc, char **argv) {
    McpState st;
    memset(&st, 0, sizeof(st));
    (void)snprintf(st.protocol_version, sizeof(st.protocol_version), "2025-06-18");
    st.use_structured = true;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_mcp_usage();
            return 0;
        } else if (strcmp(argv[i], "--target") == 0 || strcmp(argv[i], "--host") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Missing value for %s\n", argv[i]);
                return 2;
            }
            (void)snprintf(st.default_target, sizeof(st.default_target), "%s", argv[++i]);
        } else if (strncmp(argv[i], "--target=", 9u) == 0) {
            (void)snprintf(st.default_target, sizeof(st.default_target), "%s", argv[i] + 9u);
        } else if (strncmp(argv[i], "--host=", 7u) == 0) {
            (void)snprintf(st.default_target, sizeof(st.default_target), "%s", argv[i] + 7u);
        } else if (strcmp(argv[i], "--port") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Missing value for --port\n");
                return 2;
            }
            char *endp = NULL;
            long p = strtol(argv[++i], &endp, 10);
            if (!endp || *endp != '\0' || p <= 0 || p > 65535) {
                fprintf(stderr, "Invalid --port\n");
                return 2;
            }
            st.default_port = (int)p;
        } else if (strncmp(argv[i], "--port=", 7u) == 0) {
            char *endp = NULL;
            long p = strtol(argv[i] + 7u, &endp, 10);
            if (!endp || *endp != '\0' || p <= 0 || p > 65535) {
                fprintf(stderr, "Invalid --port\n");
                return 2;
            }
            st.default_port = (int)p;
        } else {
            fprintf(stderr, "Unknown mcp option: %s\n", argv[i]);
            print_mcp_usage();
            return 2;
        }
    }

#ifdef _WIN32
    (void)_setmode(_fileno(stdin), _O_BINARY);
    (void)_setmode(_fileno(stdout), _O_BINARY);
#endif

    StrBuf line;
    strbuf_init(&line);
    bool too_large = false;
    while (read_stdin_line(&line, &too_large)) {
        if (too_large) {
            mcp_send_error(NULL, -32600, "JSON-RPC frame exceeds 4 MiB limit");
            continue;
        }
        /* Skip blank / whitespace-only lines. */
        size_t s = 0u;
        while (s < line.len && isspace((unsigned char)line.data[s])) {
            s++;
        }
        if (s == line.len) {
            continue;
        }
        handle_jsonrpc_line(&st, line.data + s, line.len - s);
    }

    strbuf_free(&line);
    return 0;
}
