/*
 * fastcontrol: Native GUI Observation And Automation Core Engine
 *
 * Implements lazy FcGuiEngine, bounded LRU snapshot registry (8 slots, 120 s TTL)
 * with ref-pinned concurrency safety, unique semantic rebind, modal-blocked 409 guard,
 * Playwright-style compact AX formatter, and all 9 /api/gui HTTP handlers.
 *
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
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* =========================================================================
 * Status And Role Metadata Tables
 * ========================================================================= */

const char *fc_gui_status_code_str(FcGuiStatus st) {
    switch (st) {
        case FC_GUI_OK:                   return "ok";
        case FC_GUI_ERR_INVALID:          return "invalid_argument";
        case FC_GUI_ERR_NOMEM:            return "out_of_memory";
        case FC_GUI_ERR_IO:               return "io_error";
        case FC_GUI_ERR_UNSUPPORTED:      return "unsupported";
        case FC_GUI_ERR_PERM_SCREEN:      return "permission_screen_recording";
        case FC_GUI_ERR_PERM_AX:          return "permission_accessibility";
        case FC_GUI_ERR_NOT_FOUND:        return "not_found";
        case FC_GUI_ERR_SNAPSHOT_EXPIRED: return "snapshot_expired";
        case FC_GUI_ERR_STALE_REF:        return "stale_ref";
        case FC_GUI_ERR_MODAL_BLOCKED:    return "modal_blocked";
        case FC_GUI_ERR_NOT_ACTIONABLE:   return "not_actionable";
        case FC_GUI_ERR_SECURE_FIELD:     return "secure_field_blocked";
        case FC_GUI_ERR_TIMEOUT:          return "timeout";
        case FC_GUI_ERR_BUSY:             return "busy";
        case FC_GUI_ERR_NOT_MODIFIED:     return "not_modified";
        case FC_GUI_ERR_CANCELLED:        return "cancelled";
        default:                          return "internal_error";
    }
}

int fc_gui_status_http_code(FcGuiStatus st) {
    switch (st) {
        case FC_GUI_OK:                   return 200;
        case FC_GUI_ERR_NOT_MODIFIED:     return 304;
        case FC_GUI_ERR_INVALID:          return 400;
        case FC_GUI_ERR_PERM_SCREEN:      return 403;
        case FC_GUI_ERR_PERM_AX:          return 403;
        case FC_GUI_ERR_SECURE_FIELD:     return 403;
        case FC_GUI_ERR_NOT_FOUND:        return 404;
        case FC_GUI_ERR_SNAPSHOT_EXPIRED: return 409;
        case FC_GUI_ERR_STALE_REF:        return 409;
        case FC_GUI_ERR_MODAL_BLOCKED:    return 409;
        case FC_GUI_ERR_NOT_ACTIONABLE:   return 422;
        case FC_GUI_ERR_BUSY:             return 429;
        case FC_GUI_ERR_UNSUPPORTED:      return 503;
        case FC_GUI_ERR_TIMEOUT:          return 504;
        case FC_GUI_ERR_NOMEM:            return 500;
        case FC_GUI_ERR_IO:               return 500;
        case FC_GUI_ERR_CANCELLED:        return 500;
        default:                          return 500;
    }
}

typedef struct RoleEntry {
    FcGuiRole role;
    const char *name;
} RoleEntry;

static const RoleEntry kRoles[] = {
    {FC_ROLE_UNKNOWN,     "unknown"},
    {FC_ROLE_WINDOW,      "window"},
    {FC_ROLE_DIALOG,      "dialog"},
    {FC_ROLE_SHEET,       "sheet"},
    {FC_ROLE_ALERT,       "alert"},
    {FC_ROLE_PANE,        "pane"},
    {FC_ROLE_GROUP,       "group"},
    {FC_ROLE_TOOLBAR,     "toolbar"},
    {FC_ROLE_MENUBAR,     "menubar"},
    {FC_ROLE_MENU,        "menu"},
    {FC_ROLE_MENUITEM,    "menuitem"},
    {FC_ROLE_BUTTON,      "button"},
    {FC_ROLE_LINK,        "link"},
    {FC_ROLE_TEXTFIELD,   "textfield"},
    {FC_ROLE_TEXTAREA,    "textarea"},
    {FC_ROLE_SEARCHFIELD, "searchfield"},
    {FC_ROLE_PASSWORD,    "password"},
    {FC_ROLE_CHECKBOX,    "checkbox"},
    {FC_ROLE_RADIO,       "radio"},
    {FC_ROLE_SWITCH,      "switch"},
    {FC_ROLE_COMBOBOX,    "combobox"},
    {FC_ROLE_LISTBOX,     "listbox"},
    {FC_ROLE_LISTITEM,    "listitem"},
    {FC_ROLE_TABLIST,     "tablist"},
    {FC_ROLE_TAB,         "tab"},
    {FC_ROLE_TABLE,       "table"},
    {FC_ROLE_ROW,         "row"},
    {FC_ROLE_CELL,        "cell"},
    {FC_ROLE_TREE,        "tree"},
    {FC_ROLE_TREEITEM,    "treeitem"},
    {FC_ROLE_SLIDER,      "slider"},
    {FC_ROLE_SCROLLBAR,   "scrollbar"},
    {FC_ROLE_PROGRESSBAR, "progressbar"},
    {FC_ROLE_IMAGE,       "image"},
    {FC_ROLE_TEXT,        "text"},
    {FC_ROLE_HEADING,     "heading"},
    {FC_ROLE_WEBAREA,     "webarea"}
};

const char *fc_gui_role_str(FcGuiRole role) {
    for (size_t i = 0u; i < sizeof(kRoles) / sizeof(kRoles[0]); i++) {
        if (kRoles[i].role == role) {
            return kRoles[i].name;
        }
    }
    return "unknown";
}

FcGuiRole fc_gui_role_from_str(const char *s) {
    if (!s || s[0] == '\0') {
        return FC_ROLE_UNKNOWN;
    }
    for (size_t i = 0u; i < sizeof(kRoles) / sizeof(kRoles[0]); i++) {
        if (strcasecmp(s, kRoles[i].name) == 0) {
            return kRoles[i].role;
        }
    }
    return FC_ROLE_UNKNOWN;
}

/* =========================================================================
 * Engine Data Structures And Snapshot Registry (8 Slots, 120 s TTL, LRU)
 * ========================================================================= */

typedef struct FcGuiSnapshotSlot {
    bool occupied;
    uint32_t pin_count;
    char snapshot_id[FC_GUI_SNAP_ID_CAP];
    uint64_t created_ms;
    uint64_t last_used_ms;
    bool has_transform;
    FcGuiTransform transform;
    uint64_t exact_hash;
    uint64_t dhash;
    char exact_hash_hex[FC_GUI_HASH_HEX_CAP];
    char dhash_hex[FC_GUI_HASH_HEX_CAP];
    bool has_ax;
    FcGuiAxTree ax_tree;
} FcGuiSnapshotSlot;

struct FcGuiEngine {
    Hub *hub;
    pthread_mutex_t mu;
    pthread_mutex_t act_mu;
    uint64_t next_snap_seq;
    uint64_t snapshot_ttl_ms;
    FcGuiSnapshotSlot slots[FC_GUI_SNAPSHOT_CACHE_CAP];
    bool has_last_frame;
    FcGuiRawFrame last_frame;
};

static const char *gui_platform_str(void) {
#ifdef __APPLE__
    return "darwin";
#elif defined(_WIN32)
    return "windows";
#else
    return "linux";
#endif
}

static void gui_sleep_ms(uint32_t ms) {
    if (ms == 0u) return;
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    (void)nanosleep(&ts, NULL);
}

static void slot_clear_locked(FcGuiSnapshotSlot *slot) {
    if (!slot) return;
    if (slot->has_ax) {
        fc_gui_ax_tree_free(&slot->ax_tree);
    }
    memset(slot, 0, sizeof(*slot));
}

FcGuiEngine *fc_gui_engine_create(Hub *hub) {
    FcGuiEngine *eng = (FcGuiEngine *)calloc(1u, sizeof(*eng));
    if (!eng) {
        return NULL;
    }
    eng->hub = hub;
    eng->snapshot_ttl_ms = FC_GUI_SNAPSHOT_TTL_MS;
    pthread_mutex_init(&eng->mu, NULL);
    pthread_mutex_init(&eng->act_mu, NULL);
    return eng;
}

void fc_gui_engine_destroy(FcGuiEngine *eng) {
    if (!eng) {
        return;
    }
    pthread_mutex_lock(&eng->mu);
    for (size_t i = 0u; i < FC_GUI_SNAPSHOT_CACHE_CAP; i++) {
        slot_clear_locked(&eng->slots[i]);
    }
    if (eng->has_last_frame) {
        fc_gui_raw_frame_free(&eng->last_frame);
        eng->has_last_frame = false;
    }
    pthread_mutex_unlock(&eng->mu);

    fc_gui_platform_shutdown();

    pthread_mutex_destroy(&eng->act_mu);
    pthread_mutex_destroy(&eng->mu);
    free(eng);
}

/* Test-support TTL override (used by tests/test_core.c). */
void fc_gui_engine_set_snapshot_ttl_ms(FcGuiEngine *eng, uint64_t ttl_ms) {
    if (!eng) return;
    pthread_mutex_lock(&eng->mu);
    eng->snapshot_ttl_ms = ttl_ms;
    pthread_mutex_unlock(&eng->mu);
}

static bool slot_is_expired_locked(const FcGuiEngine *eng, const FcGuiSnapshotSlot *slot, uint64_t now_ms) {
    if (!slot->occupied) return true;
    if (now_ms < slot->created_ms) return false;
    return (now_ms - slot->created_ms) > eng->snapshot_ttl_ms;
}

static void prune_expired_locked(FcGuiEngine *eng, uint64_t now_ms) {
    for (size_t i = 0u; i < FC_GUI_SNAPSHOT_CACHE_CAP; i++) {
        if (eng->slots[i].occupied && eng->slots[i].pin_count == 0u &&
            slot_is_expired_locked(eng, &eng->slots[i], now_ms)) {
            slot_clear_locked(&eng->slots[i]);
        }
    }
}

/* Ownership of ax_tree_move (if non-NULL) transfers into the registry on success. */
static bool engine_store_snapshot(FcGuiEngine *eng,
                                  const FcGuiTransform *opt_tr,
                                  uint64_t exact_hash,
                                  uint64_t dhash,
                                  const char *exact_hex,
                                  const char *dhash_hex,
                                  FcGuiAxTree *ax_tree_move,
                                  char out_snap_id[FC_GUI_SNAP_ID_CAP]) {
    if (!eng || !out_snap_id) {
        return false;
    }
    out_snap_id[0] = '\0';

    uint64_t now = monotonic_ms();
    pthread_mutex_lock(&eng->mu);
    prune_expired_locked(eng, now);

    /* Pick empty slot, else oldest LRU unpinned slot */
    size_t target_idx = FC_GUI_SNAPSHOT_CACHE_CAP;
    uint64_t oldest_lru = UINT64_MAX;
    for (size_t i = 0u; i < FC_GUI_SNAPSHOT_CACHE_CAP; i++) {
        if (!eng->slots[i].occupied) {
            target_idx = i;
            break;
        }
        if (eng->slots[i].pin_count == 0u && eng->slots[i].last_used_ms <= oldest_lru) {
            oldest_lru = eng->slots[i].last_used_ms;
            target_idx = i;
        }
    }

    if (target_idx >= FC_GUI_SNAPSHOT_CACHE_CAP) {
        pthread_mutex_unlock(&eng->mu);
        return false;
    }

    FcGuiSnapshotSlot *slot = &eng->slots[target_idx];
    slot_clear_locked(slot);

    eng->next_snap_seq++;
    (void)snprintf(slot->snapshot_id, sizeof(slot->snapshot_id),
                   "snap_%" PRIu64, eng->next_snap_seq);
    slot->occupied = true;
    slot->pin_count = 0u;
    slot->created_ms = now;
    slot->last_used_ms = now;

    if (opt_tr) {
        slot->has_transform = true;
        slot->transform = *opt_tr;
    }
    slot->exact_hash = exact_hash;
    slot->dhash = dhash;
    if (exact_hex && exact_hex[0]) {
        (void)snprintf(slot->exact_hash_hex, sizeof(slot->exact_hash_hex), "%s", exact_hex);
    }
    if (dhash_hex && dhash_hex[0]) {
        (void)snprintf(slot->dhash_hex, sizeof(slot->dhash_hex), "%s", dhash_hex);
    }

    if (ax_tree_move) {
        slot->has_ax = true;
        slot->ax_tree = *ax_tree_move;
        (void)snprintf(slot->ax_tree.snapshot_id, sizeof(slot->ax_tree.snapshot_id),
                       "%s", slot->snapshot_id);
        memset(ax_tree_move, 0, sizeof(*ax_tree_move));
    }

    (void)snprintf(out_snap_id, FC_GUI_SNAP_ID_CAP, "%s", slot->snapshot_id);
    pthread_mutex_unlock(&eng->mu);
    return true;
}

/* Pins a snapshot slot by ID (or most recent matching requirement if snap_id is NULL/empty). */
static FcGuiSnapshotSlot *engine_pin_snapshot(FcGuiEngine *eng,
                                              const char *snap_id,
                                              bool require_ax,
                                              bool require_transform) {
    if (!eng) return NULL;
    uint64_t now = monotonic_ms();
    pthread_mutex_lock(&eng->mu);
    prune_expired_locked(eng, now);

    FcGuiSnapshotSlot *best = NULL;
    if (snap_id && snap_id[0] != '\0') {
        for (size_t i = 0u; i < FC_GUI_SNAPSHOT_CACHE_CAP; i++) {
            FcGuiSnapshotSlot *s = &eng->slots[i];
            if (s->occupied && strcmp(s->snapshot_id, snap_id) == 0) {
                if (slot_is_expired_locked(eng, s, now)) {
                    break;
                }
                if ((require_ax && !s->has_ax) || (require_transform && !s->has_transform)) {
                    break;
                }
                best = s;
                break;
            }
        }
    } else {
        uint64_t newest = 0u;
        for (size_t i = 0u; i < FC_GUI_SNAPSHOT_CACHE_CAP; i++) {
            FcGuiSnapshotSlot *s = &eng->slots[i];
            if (!s->occupied || slot_is_expired_locked(eng, s, now)) continue;
            if (require_ax && !s->has_ax) continue;
            if (require_transform && !s->has_transform) continue;
            if (!best || s->created_ms >= newest) {
                newest = s->created_ms;
                best = s;
            }
        }
    }

    if (best) {
        best->pin_count++;
        best->last_used_ms = now;
    }
    pthread_mutex_unlock(&eng->mu);
    return best;
}

static void engine_unpin_snapshot(FcGuiEngine *eng, FcGuiSnapshotSlot *slot) {
    if (!eng || !slot) return;
    pthread_mutex_lock(&eng->mu);
    if (slot->pin_count > 0u) {
        slot->pin_count--;
    }
    pthread_mutex_unlock(&eng->mu);
}

static bool engine_clone_raw_frame(const FcGuiRawFrame *src, FcGuiRawFrame *dst) {
    memset(dst, 0, sizeof(*dst));
    if (!src || !src->bgra || src->width == 0u || src->height == 0u ||
        src->stride < src->width * 4u) {
        return false;
    }
    size_t bytes = (size_t)src->stride * (size_t)src->height;
    uint8_t *copy = (uint8_t *)malloc(bytes);
    if (!copy) {
        return false;
    }
    memcpy(copy, src->bgra, bytes);
    *dst = *src;
    dst->bgra = copy;
    return true;
}

static void engine_diff_and_update_last_frame(FcGuiEngine *eng,
                                              const FcGuiRawFrame *curr,
                                              FcGuiFrameDiff *out_diff) {
    memset(out_diff, 0, sizeof(*out_diff));
    if (!eng || !curr || !curr->bgra) return;

    FcGuiRawFrame prev_copy;
    bool have_prev = false;

    pthread_mutex_lock(&eng->mu);
    if (eng->has_last_frame && eng->last_frame.bgra) {
        have_prev = engine_clone_raw_frame(&eng->last_frame, &prev_copy);
    }
    pthread_mutex_unlock(&eng->mu);

    if (have_prev) {
        fc_gui_image_diff(&prev_copy, curr, out_diff);
        fc_gui_raw_frame_free(&prev_copy);
    }

    FcGuiRawFrame next_last;
    if (engine_clone_raw_frame(curr, &next_last)) {
        pthread_mutex_lock(&eng->mu);
        if (eng->has_last_frame) {
            fc_gui_raw_frame_free(&eng->last_frame);
        }
        eng->last_frame = next_last;
        eng->has_last_frame = true;
        pthread_mutex_unlock(&eng->mu);
    }
}

static bool engine_find_hash_dhash(FcGuiEngine *eng, const char *hash_hex, uint64_t *out_dhash) {
    if (!eng || !hash_hex || hash_hex[0] == '\0') return false;
    bool found = false;
    pthread_mutex_lock(&eng->mu);
    if (eng->has_last_frame && eng->last_frame.exact_hash_hex[0] &&
        strcasecmp(eng->last_frame.exact_hash_hex, hash_hex) == 0) {
        if (out_dhash) *out_dhash = eng->last_frame.dhash;
        found = true;
    } else {
        for (size_t i = 0u; i < FC_GUI_SNAPSHOT_CACHE_CAP; i++) {
            const FcGuiSnapshotSlot *s = &eng->slots[i];
            if (s->occupied && s->exact_hash_hex[0] &&
                strcasecmp(s->exact_hash_hex, hash_hex) == 0) {
                if (out_dhash) *out_dhash = s->dhash;
                found = true;
                break;
            }
        }
    }
    pthread_mutex_unlock(&eng->mu);
    return found;
}

/* Test helpers exposed for tests/test_core.c */
bool fc_gui_engine_store_test_snapshot(FcGuiEngine *eng,
                                       const FcGuiTransform *tr,
                                       const FcGuiAxTree *ax,
                                       const FcGuiRawFrame *frame,
                                       char out_id[FC_GUI_SNAP_ID_CAP]) {
    FcGuiAxTree copy_tree;
    memset(&copy_tree, 0, sizeof(copy_tree));
    FcGuiAxTree *tree_ptr = NULL;
    if (ax) {
        copy_tree = *ax;
        copy_tree.nodes = NULL;
        copy_tree.capacity = 0u;
        if (ax->count > 0u && ax->nodes) {
            copy_tree.nodes = (FcGuiAxNode *)calloc(ax->count, sizeof(FcGuiAxNode));
            if (!copy_tree.nodes) return false;
            memcpy(copy_tree.nodes, ax->nodes, (size_t)ax->count * sizeof(FcGuiAxNode));
            for (uint32_t i = 0u; i < ax->count; i++) {
                copy_tree.nodes[i].platform_ref = NULL;
            }
            copy_tree.capacity = ax->count;
        }
        tree_ptr = &copy_tree;
    }
    uint64_t eh = frame ? frame->exact_hash : 0u;
    uint64_t dh = frame ? frame->dhash : 0u;
    const char *eh_hex = frame ? frame->exact_hash_hex : NULL;
    const char *dh_hex = frame ? frame->dhash_hex : NULL;
    bool ok = engine_store_snapshot(eng, tr, eh, dh, eh_hex, dh_hex, tree_ptr, out_id);
    if (!ok && tree_ptr) {
        fc_gui_ax_tree_free(tree_ptr);
    }
    return ok;
}

FcGuiStatus fc_gui_engine_lookup_test_snapshot(FcGuiEngine *eng,
                                               const char *snap_id,
                                               FcGuiTransform *out_tr) {
    FcGuiSnapshotSlot *slot = engine_pin_snapshot(eng, snap_id, false, false);
    if (!slot) {
        return FC_GUI_ERR_SNAPSHOT_EXPIRED;
    }
    if (out_tr && slot->has_transform) {
        *out_tr = slot->transform;
    }
    engine_unpin_snapshot(eng, slot);
    return FC_GUI_OK;
}

/* =========================================================================
 * ETag / If-None-Match Parsing And Base64 Encoding
 * ========================================================================= */

bool fc_gui_etag_matches(const char *if_none_match, const char *exact_hash_hex) {
    if (!if_none_match || !exact_hash_hex || exact_hash_hex[0] == '\0') {
        return false;
    }
    const char *p = if_none_match;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (*p == '\0') break;

        if (*p == '*') {
            return true;
        }
        if ((p[0] == 'W' || p[0] == 'w') && p[1] == '/') {
            p += 2;
        }
        bool quoted = (*p == '"');
        if (quoted) p++;
        const char *start = p;
        while (*p != '\0' && (quoted ? (*p != '"') : (*p != ',' && *p != ' ' && *p != '\t'))) {
            p++;
        }
        size_t tlen = (size_t)(p - start);
        if (quoted && *p == '"') p++;

        if (tlen == strlen(exact_hash_hex) && strncasecmp(start, exact_hash_hex, tlen) == 0) {
            return true;
        }
        while (*p != '\0' && *p != ',') p++;
    }
    return false;
}

static char *gui_base64_encode(const uint8_t *data, size_t len, size_t *out_len) {
    static const char kB64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (out_len) *out_len = 0u;
    if (!data && len > 0u) return NULL;
    size_t enc_len = ((len + 2u) / 3u) * 4u;
    char *out = (char *)malloc(enc_len + 1u);
    if (!out) return NULL;

    size_t j = 0u;
    for (size_t i = 0u; i < len; i += 3u) {
        uint32_t v = ((uint32_t)data[i]) << 16;
        if (i + 1u < len) v |= ((uint32_t)data[i + 1u]) << 8;
        if (i + 2u < len) v |= (uint32_t)data[i + 2u];

        out[j++] = kB64[(v >> 18) & 0x3Fu];
        out[j++] = kB64[(v >> 12) & 0x3Fu];
        out[j++] = (i + 1u < len) ? kB64[(v >> 6) & 0x3Fu] : '=';
        out[j++] = (i + 2u < len) ? kB64[v & 0x3Fu] : '=';
    }
    out[j] = '\0';
    if (out_len) *out_len = j;
    return out;
}

/* =========================================================================
 * AX Normalization, Password Guard, And Compact Playwright-Style Formatter
 * ========================================================================= */

static void enforce_node_redaction(FcGuiAxNode *n) {
    if (!n) return;
    if (n->role == FC_ROLE_PASSWORD || (n->states & FC_STATE_PASSWORD) != 0u) {
        n->role = FC_ROLE_PASSWORD;
        n->states |= FC_STATE_PASSWORD;
        (void)snprintf(n->value, sizeof(n->value), "[REDACTED]");
    }
}

static bool is_non_interactive_container_role(FcGuiRole role) {
    switch (role) {
        case FC_ROLE_WINDOW:
        case FC_ROLE_DIALOG:
        case FC_ROLE_SHEET:
        case FC_ROLE_ALERT:
        case FC_ROLE_PANE:
        case FC_ROLE_GROUP:
        case FC_ROLE_TOOLBAR:
        case FC_ROLE_MENUBAR:
        case FC_ROLE_SCROLLBAR:
        case FC_ROLE_WEBAREA:
            return true;
        default:
            return false;
    }
}

static void normalize_ax_tree(FcGuiAxTree *tree) {
    if (!tree || !tree->nodes) return;
    const uint32_t kInteractiveActions =
        FC_ACT_PRESS | FC_ACT_SET_VALUE | FC_ACT_TOGGLE |
        FC_ACT_SELECT | FC_ACT_EXPAND | FC_ACT_SHOW_MENU;
    for (uint32_t i = 0u; i < tree->count; i++) {
        FcGuiAxNode *n = &tree->nodes[i];
        enforce_node_redaction(n);
        uint32_t num = i + 1u;
        (void)snprintf(n->ref, sizeof(n->ref), "e%u", num);
        if (!is_non_interactive_container_role(n->role) &&
            (n->actions & kInteractiveActions) != 0u) {
            n->is_interactive = true;
        }
        bool valid_som_bounds = isfinite(n->bounds.x) && isfinite(n->bounds.y) &&
                                isfinite(n->bounds.w) && isfinite(n->bounds.h) &&
                                n->bounds.w >= 4.0 && n->bounds.h >= 4.0;
        if (n->is_interactive && (n->states & FC_STATE_OFFSCREEN) == 0u && valid_som_bounds) {
            n->som_id = num;
        } else {
            n->som_id = 0u;
        }
    }
}

/* Test helpers exposed for tests/test_core.c */
void fc_gui_test_normalize_ax_tree(FcGuiAxTree *tree) {
    normalize_ax_tree(tree);
}

static void append_escaped_compact(StrBuf *sb, const char *s, size_t max_chars) {
    if (!s) return;
    size_t emitted = 0u;
    for (size_t i = 0u; s[i] != '\0' && emitted < max_chars; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\r' || c == '\n' || c == '\t') {
            (void)strbuf_append(sb, " ", 1u);
            emitted++;
        } else if (c == '"') {
            (void)strbuf_append(sb, "\\\"", 2u);
            emitted++;
        } else if (c >= 0x20u) {
            (void)strbuf_append(sb, &s[i], 1u);
            emitted++;
        }
    }
    if (s[0] != '\0' && strlen(s) > max_chars) {
        (void)strbuf_append_str(sb, "...");
    }
}

char *fc_gui_ax_format_compact(const FcGuiAxTree *tree, size_t *out_len) {
    if (out_len) *out_len = 0u;
    if (!tree) {
        return NULL;
    }

    StrBuf sb;
    strbuf_init(&sb);

    if (tree->app_name[0] != '\0' || tree->window_title[0] != '\0') {
        char hdr[384];
        (void)snprintf(hdr, sizeof(hdr), "# window %u (%s) \"%s\" (%.0f,%.0f %.0fx%.0f)\n",
                       tree->window_id,
                       tree->app_name[0] ? tree->app_name : "App",
                       tree->window_title,
                       tree->window_bounds.x, tree->window_bounds.y,
                       tree->window_bounds.w, tree->window_bounds.h);
        if (!strbuf_append_str(&sb, hdr)) {
            strbuf_free(&sb);
            return NULL;
        }
    }

    for (uint32_t i = 0u; i < tree->count; i++) {
        const FcGuiAxNode *n = &tree->nodes[i];
        uint16_t indent_depth = (n->depth > 16u) ? 16u : n->depth;
        for (uint16_t d = 0u; d < indent_depth; d++) {
            (void)strbuf_append(&sb, "  ", 2u);
        }

        if (n->ref[0] != '\0') {
            (void)strbuf_append(&sb, "[", 1u);
            (void)strbuf_append_str(&sb, n->ref);
            (void)strbuf_append(&sb, "] ", 2u);
        } else {
            (void)strbuf_append(&sb, "- ", 2u);
        }

        (void)strbuf_append_str(&sb, fc_gui_role_str(n->role));

        if (n->name[0] != '\0') {
            (void)strbuf_append(&sb, " \"", 2u);
            append_escaped_compact(&sb, n->name, 120u);
            (void)strbuf_append(&sb, "\"", 1u);
        }

        bool is_pw = (n->role == FC_ROLE_PASSWORD || (n->states & FC_STATE_PASSWORD) != 0u);
        if (is_pw) {
            (void)strbuf_append_str(&sb, " value=\"[REDACTED]\"");
        } else if (n->value[0] != '\0' && strcmp(n->value, n->name) != 0) {
            (void)strbuf_append_str(&sb, " value=\"");
            append_escaped_compact(&sb, n->value, 80u);
            (void)strbuf_append(&sb, "\"", 1u);
        }

        if (n->identifier[0] != '\0') {
            (void)strbuf_append(&sb, " #", 2u);
            append_escaped_compact(&sb, n->identifier, 64u);
        }

        if ((n->states & FC_STATE_ENABLED) == 0u && n->is_interactive) (void)strbuf_append_str(&sb, " disabled");
        if ((n->states & FC_STATE_FOCUSED) != 0u)   (void)strbuf_append_str(&sb, " focused");
        if ((n->states & FC_STATE_CHECKED) != 0u)   (void)strbuf_append_str(&sb, " checked");
        if ((n->states & FC_STATE_MIXED) != 0u)     (void)strbuf_append_str(&sb, " mixed");
        if ((n->states & FC_STATE_SELECTED) != 0u)  (void)strbuf_append_str(&sb, " selected");
        if ((n->states & FC_STATE_EXPANDED) != 0u)  (void)strbuf_append_str(&sb, " expanded");
        if ((n->states & FC_STATE_READONLY) != 0u)  (void)strbuf_append_str(&sb, " readonly");
        if ((n->states & FC_STATE_MODAL) != 0u)     (void)strbuf_append_str(&sb, " modal");
        if ((n->states & FC_STATE_DEFAULT) != 0u)   (void)strbuf_append_str(&sb, " default");
        if ((n->states & FC_STATE_OFFSCREEN) != 0u) (void)strbuf_append_str(&sb, " offscreen");
        if ((n->states & FC_STATE_BUSY) != 0u)      (void)strbuf_append_str(&sb, " busy");

        if (isfinite(n->bounds.x) && isfinite(n->bounds.y) &&
            isfinite(n->bounds.w) && isfinite(n->bounds.h) &&
            n->bounds.w > 0.0 && n->bounds.h > 0.0) {
            char bstr[96];
            (void)snprintf(bstr, sizeof(bstr), " (%lld,%lld %lldx%lld)",
                           (long long)llround(n->bounds.x),
                           (long long)llround(n->bounds.y),
                           (long long)llround(n->bounds.w),
                           (long long)llround(n->bounds.h));
            (void)strbuf_append_str(&sb, bstr);
        }

        (void)strbuf_append(&sb, "\n", 1u);
    }

    if (!sb.data) {
        if (!strbuf_reserve(&sb, 1u)) return NULL;
    }
    if (out_len) *out_len = sb.len;
    return sb.data;
}

/* =========================================================================
 * JSON Serialization Helpers
 * ========================================================================= */

static yyjson_mut_val *json_rect(yyjson_mut_doc *doc, const FcGuiRect *r) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_real(doc, o, "x", isfinite(r->x) ? r->x : 0.0);
    yyjson_mut_obj_add_real(doc, o, "y", isfinite(r->y) ? r->y : 0.0);
    yyjson_mut_obj_add_real(doc, o, "w", isfinite(r->w) ? r->w : 0.0);
    yyjson_mut_obj_add_real(doc, o, "h", isfinite(r->h) ? r->h : 0.0);
    return o;
}

static yyjson_mut_val *json_transform(yyjson_mut_doc *doc, const FcGuiTransform *tr) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, o, "coordSpace",
                              tr->coord_space_name[0] ? tr->coord_space_name : fc_gui_platform_coord_space_name());
    yyjson_mut_obj_add_real(doc, o, "originX", tr->origin_x);
    yyjson_mut_obj_add_real(doc, o, "originY", tr->origin_y);
    yyjson_mut_obj_add_real(doc, o, "sourceW", tr->source_w);
    yyjson_mut_obj_add_real(doc, o, "sourceH", tr->source_h);
    yyjson_mut_obj_add_uint(doc, o, "backingW", tr->backing_w);
    yyjson_mut_obj_add_uint(doc, o, "backingH", tr->backing_h);
    yyjson_mut_obj_add_uint(doc, o, "imageW", tr->image_w);
    yyjson_mut_obj_add_uint(doc, o, "imageH", tr->image_h);
    yyjson_mut_obj_add_real(doc, o, "dpiScale", tr->dpi_scale);
    yyjson_mut_obj_add_uint(doc, o, "displayId", tr->display_id);
    yyjson_mut_obj_add_uint(doc, o, "windowId", tr->window_id);
    yyjson_mut_obj_add_bool(doc, o, "cropped", tr->cropped);
    return o;
}

static yyjson_mut_val *json_displays_arr(yyjson_mut_doc *doc, const FcGuiDisplayList *list) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    if (!list) return arr;
    for (uint32_t i = 0u; i < list->count && i < FC_GUI_MAX_DISPLAYS; i++) {
        const FcGuiDisplayInfo *d = &list->items[i];
        yyjson_mut_val *o = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc, o, "displayId", d->display_id);
        yyjson_mut_obj_add_strcpy(doc, o, "name", d->name);
        yyjson_mut_obj_add_val(doc, o, "bounds", json_rect(doc, &d->bounds));
        yyjson_mut_obj_add_val(doc, o, "workArea", json_rect(doc, &d->work_area));
        yyjson_mut_obj_add_uint(doc, o, "backingWidth", d->backing_w);
        yyjson_mut_obj_add_uint(doc, o, "backingHeight", d->backing_h);
        yyjson_mut_obj_add_real(doc, o, "dpiScale", d->dpi_scale);
        yyjson_mut_obj_add_bool(doc, o, "primary", d->is_primary);
        yyjson_mut_arr_add_val(arr, o);
    }
    return arr;
}

static yyjson_mut_val *json_window_obj(yyjson_mut_doc *doc, const FcGuiWindowInfo *w) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "windowId", w->window_id);
    yyjson_mut_obj_add_int(doc, o, "pid", w->pid);
    yyjson_mut_obj_add_uint(doc, o, "displayId", w->display_id);
    yyjson_mut_obj_add_val(doc, o, "bounds", json_rect(doc, &w->bounds));
    yyjson_mut_obj_add_bool(doc, o, "focused", w->is_focused);
    yyjson_mut_obj_add_bool(doc, o, "minimized", w->is_minimized);
    yyjson_mut_obj_add_bool(doc, o, "onscreen", w->is_onscreen);
    yyjson_mut_obj_add_bool(doc, o, "codingApp", w->is_coding_app);
    yyjson_mut_obj_add_bool(doc, o, "modal", w->is_modal);
    yyjson_mut_obj_add_strcpy(doc, o, "appName", w->app_name);
    yyjson_mut_obj_add_strcpy(doc, o, "bundleOrExe", w->bundle_or_exe);
    yyjson_mut_obj_add_strcpy(doc, o, "title", w->title);
    return o;
}

static yyjson_mut_val *json_modals_arr(yyjson_mut_doc *doc, const FcGuiModalList *list) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    if (!list) return arr;
    for (uint32_t i = 0u; i < list->count && i < FC_GUI_MAX_MODALS; i++) {
        const FcGuiModalInfo *m = &list->items[i];
        yyjson_mut_val *o = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc, o, "windowId", m->window_id);
        yyjson_mut_obj_add_uint(doc, o, "parentWindowId", m->parent_window_id);
        yyjson_mut_obj_add_int(doc, o, "pid", m->pid);
        yyjson_mut_obj_add_strcpy(doc, o, "kind", m->kind[0] ? m->kind : "dialog");
        yyjson_mut_obj_add_strcpy(doc, o, "appName", m->app_name);
        yyjson_mut_obj_add_strcpy(doc, o, "title", m->title);
        yyjson_mut_obj_add_strcpy(doc, o, "message", m->message);
        yyjson_mut_obj_add_val(doc, o, "bounds", json_rect(doc, &m->bounds));
        yyjson_mut_val *barr = yyjson_mut_arr(doc);
        for (uint32_t b = 0u; b < m->button_count && b < 8u; b++) {
            yyjson_mut_val *bo = yyjson_mut_obj(doc);
            if (m->buttons[b].ref[0]) {
                yyjson_mut_obj_add_strcpy(doc, bo, "ref", m->buttons[b].ref);
            }
            yyjson_mut_obj_add_strcpy(doc, bo, "label", m->buttons[b].label);
            yyjson_mut_obj_add_bool(doc, bo, "default", m->buttons[b].is_default);
            yyjson_mut_obj_add_bool(doc, bo, "cancel", m->buttons[b].is_cancel);
            yyjson_mut_obj_add_val(doc, bo, "bounds", json_rect(doc, &m->buttons[b].bounds));
            yyjson_mut_arr_add_val(barr, bo);
        }
        yyjson_mut_obj_add_val(doc, o, "buttons", barr);
        yyjson_mut_arr_add_val(arr, o);
    }
    return arr;
}

static yyjson_mut_val *json_ax_node(yyjson_mut_doc *doc, const FcGuiAxTree *opt_tree, const FcGuiAxNode *n) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    bool is_pw = (n->role == FC_ROLE_PASSWORD || (n->states & FC_STATE_PASSWORD) != 0u);

    yyjson_mut_obj_add_strcpy(doc, o, "ref", n->ref);
    yyjson_mut_obj_add_uint(doc, o, "somId", n->som_id);
    if (opt_tree && n->parent_idx >= 0 && (uint32_t)n->parent_idx < opt_tree->count) {
        yyjson_mut_obj_add_strcpy(doc, o, "parentRef", opt_tree->nodes[n->parent_idx].ref);
    } else {
        yyjson_mut_obj_add_null(doc, o, "parentRef");
    }
    yyjson_mut_obj_add_uint(doc, o, "depth", n->depth);
    yyjson_mut_obj_add_str(doc, o, "role", fc_gui_role_str(is_pw ? FC_ROLE_PASSWORD : n->role));
    if (n->raw_role[0]) yyjson_mut_obj_add_strcpy(doc, o, "rawRole", n->raw_role);
    if (n->subrole[0]) yyjson_mut_obj_add_strcpy(doc, o, "subrole", n->subrole);
    yyjson_mut_obj_add_strcpy(doc, o, "name", n->name);
    yyjson_mut_obj_add_strcpy(doc, o, "value", is_pw ? "[REDACTED]" : n->value);
    yyjson_mut_obj_add_strcpy(doc, o, "identifier", n->identifier);
    yyjson_mut_obj_add_val(doc, o, "bounds", json_rect(doc, &n->bounds));

    yyjson_mut_val *st_arr = yyjson_mut_arr(doc);
    if ((n->states & FC_STATE_ENABLED) != 0u)   yyjson_mut_arr_add_str(doc, st_arr, "enabled");
    if ((n->states & FC_STATE_FOCUSED) != 0u)   yyjson_mut_arr_add_str(doc, st_arr, "focused");
    if ((n->states & FC_STATE_CHECKED) != 0u)   yyjson_mut_arr_add_str(doc, st_arr, "checked");
    if ((n->states & FC_STATE_MIXED) != 0u)     yyjson_mut_arr_add_str(doc, st_arr, "mixed");
    if ((n->states & FC_STATE_SELECTED) != 0u)  yyjson_mut_arr_add_str(doc, st_arr, "selected");
    if ((n->states & FC_STATE_EXPANDED) != 0u)  yyjson_mut_arr_add_str(doc, st_arr, "expanded");
    if ((n->states & FC_STATE_READONLY) != 0u)  yyjson_mut_arr_add_str(doc, st_arr, "readonly");
    if (is_pw)                                  yyjson_mut_arr_add_str(doc, st_arr, "password");
    if ((n->states & FC_STATE_MODAL) != 0u)     yyjson_mut_arr_add_str(doc, st_arr, "modal");
    if ((n->states & FC_STATE_OFFSCREEN) != 0u) yyjson_mut_arr_add_str(doc, st_arr, "offscreen");
    if ((n->states & FC_STATE_BUSY) != 0u)      yyjson_mut_arr_add_str(doc, st_arr, "busy");
    if ((n->states & FC_STATE_DEFAULT) != 0u)   yyjson_mut_arr_add_str(doc, st_arr, "default");
    yyjson_mut_obj_add_val(doc, o, "states", st_arr);

    yyjson_mut_val *act_arr = yyjson_mut_arr(doc);
    if ((n->actions & FC_ACT_PRESS) != 0u)      yyjson_mut_arr_add_str(doc, act_arr, "press");
    if ((n->actions & FC_ACT_SET_VALUE) != 0u)  yyjson_mut_arr_add_str(doc, act_arr, "set_value");
    if ((n->actions & FC_ACT_TOGGLE) != 0u)     yyjson_mut_arr_add_str(doc, act_arr, "toggle");
    if ((n->actions & FC_ACT_SELECT) != 0u)     yyjson_mut_arr_add_str(doc, act_arr, "select");
    if ((n->actions & FC_ACT_EXPAND) != 0u)     yyjson_mut_arr_add_str(doc, act_arr, "expand");
    if ((n->actions & FC_ACT_FOCUS) != 0u)      yyjson_mut_arr_add_str(doc, act_arr, "focus");
    if ((n->actions & FC_ACT_SCROLL) != 0u)     yyjson_mut_arr_add_str(doc, act_arr, "scroll");
    if ((n->actions & FC_ACT_SHOW_MENU) != 0u)  yyjson_mut_arr_add_str(doc, act_arr, "show_menu");
    yyjson_mut_obj_add_val(doc, o, "actions", act_arr);

    yyjson_mut_obj_add_bool(doc, o, "interactive", n->is_interactive);
    return o;
}

static yyjson_mut_val *json_diff_obj(yyjson_mut_doc *doc, const FcGuiFrameDiff *diff) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, o, "compared", diff->compared);
    yyjson_mut_obj_add_bool(doc, o, "changed", diff->changed);
    yyjson_mut_obj_add_uint(doc, o, "dhashDistance", diff->dhash_distance);
    yyjson_mut_obj_add_real(doc, o, "changedPct", diff->changed_pct);
    yyjson_mut_obj_add_val(doc, o, "bboxHost", json_rect(doc, &diff->diff_bbox_host));
    yyjson_mut_obj_add_val(doc, o, "bboxImage", json_rect(doc, &diff->diff_bbox_image));
    return o;
}

static void gui_set_json_resp(HttpResponse *resp, int status, yyjson_mut_doc *doc) {
    size_t len = 0u;
    char *s = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    resp->status = status;
    (void)snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
    (void)snprintf(resp->extra_headers, sizeof(resp->extra_headers), "Cache-Control: no-store\r\n");
    resp->body = (uint8_t *)s;
    resp->body_len = s ? len : 0u;
    resp->owns_body = (s != NULL);
}

static void gui_set_error(HttpResponse *resp,
                          FcGuiStatus st,
                          const char *msg,
                          const char *opt_snap_id,
                          const FcGuiModalList *opt_modals) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        resp->status = fc_gui_status_http_code(st);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", false);
    yyjson_mut_obj_add_str(doc, root, "code", fc_gui_status_code_str(st));
    yyjson_mut_obj_add_strcpy(doc, root, "error", msg ? msg : fc_gui_status_code_str(st));
    if (opt_snap_id && opt_snap_id[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, root, "snapshotId", opt_snap_id);
    }
    yyjson_mut_obj_add_val(doc, root, "modals", json_modals_arr(doc, opt_modals));
    gui_set_json_resp(resp, fc_gui_status_http_code(st), doc);
}

/* =========================================================================
 * Query And JSON Parsing Helpers
 * ========================================================================= */

static bool parse_bool_str(const char *s, bool def_val) {
    if (!s || s[0] == '\0') return def_val;
    if (strcmp(s, "1") == 0 || strcasecmp(s, "true") == 0 || strcasecmp(s, "yes") == 0) return true;
    if (strcmp(s, "0") == 0 || strcasecmp(s, "false") == 0 || strcasecmp(s, "no") == 0) return false;
    return def_val;
}

static uint32_t parse_u32_clamped(const char *s, uint32_t def_val, uint32_t min_v, uint32_t max_v) {
    if (!s || s[0] == '\0') return def_val;
    char *endp = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &endp, 10);
    if (errno != 0 || endp == s || *endp != '\0') return def_val;
    if (v < (unsigned long)min_v) return min_v;
    if (v > (unsigned long)max_v) return max_v;
    return (uint32_t)v;
}

static bool parse_double_strict(const char *s, double *out) {
    if (!s || s[0] == '\0' || !out) return false;
    char *endp = NULL;
    errno = 0;
    double v = strtod(s, &endp);
    if (errno != 0 || endp == s || *endp != '\0' || !isfinite(v)) return false;
    *out = v;
    return true;
}

static bool parse_region_csv(const char *s, FcGuiRect *out) {
    if (!s || !out) return false;
    double vals[4];
    const char *p = s;
    for (int i = 0; i < 4; i++) {
        char *endp = NULL;
        errno = 0;
        vals[i] = strtod(p, &endp);
        if (errno != 0 || endp == p || !isfinite(vals[i])) return false;
        if (i < 3) {
            if (*endp != ',') return false;
            p = endp + 1;
        } else {
            if (*endp != '\0') return false;
        }
    }
    if (vals[2] <= 0.0 || vals[3] <= 0.0) return false;
    out->x = vals[0];
    out->y = vals[1];
    out->w = vals[2];
    out->h = vals[3];
    return true;
}

static bool parse_region_json(yyjson_val *v, FcGuiRect *out) {
    if (!v || !yyjson_is_obj(v) || !out) return false;
    yyjson_val *vx = yyjson_obj_get(v, "x");
    yyjson_val *vy = yyjson_obj_get(v, "y");
    yyjson_val *vw = yyjson_obj_get(v, "w");
    yyjson_val *vh = yyjson_obj_get(v, "h");
    if (!vx || !vy || !vw || !vh ||
        !yyjson_is_num(vx) || !yyjson_is_num(vy) || !yyjson_is_num(vw) || !yyjson_is_num(vh)) {
        return false;
    }
    out->x = yyjson_get_num(vx);
    out->y = yyjson_get_num(vy);
    out->w = yyjson_get_num(vw);
    out->h = yyjson_get_num(vh);
    return isfinite(out->x) && isfinite(out->y) && isfinite(out->w) && isfinite(out->h) &&
           out->w > 0.0 && out->h > 0.0;
}

static FcGuiCoordSpace parse_coord_space(const char *s, FcGuiCoordSpace def_val) {
    if (!s || s[0] == '\0') return def_val;
    if (strcasecmp(s, "host") == 0) return FC_GUI_SPACE_HOST;
    if (strcasecmp(s, "image") == 0) return FC_GUI_SPACE_IMAGE;
    if (strcasecmp(s, "norm") == 0 || strcasecmp(s, "normalized") == 0) return FC_GUI_SPACE_NORM;
    return def_val;
}

static FcGuiAxMode parse_ax_mode(const char *s) {
    if (!s || s[0] == '\0') return FC_AX_MODE_INTERACTIVE;
    if (strcasecmp(s, "compact") == 0) return FC_AX_MODE_COMPACT;
    if (strcasecmp(s, "full") == 0) return FC_AX_MODE_FULL;
    return FC_AX_MODE_INTERACTIVE;
}

static FcGuiImageFormat parse_img_format(const char *s) {
    if (s && strcasecmp(s, "png") == 0) return FC_IMG_PNG;
    return FC_IMG_JPEG;
}

static void init_default_capture_opts(FcGuiCaptureOpts *opts) {
    memset(opts, 0, sizeof(*opts));
    opts->target = FC_CAP_PRIMARY_DISPLAY;
    opts->max_width = FC_GUI_DEFAULT_MAX_WIDTH;
    opts->max_height = 0u;
    opts->format = FC_IMG_JPEG;
    opts->jpeg_quality = FC_GUI_DEFAULT_JPEG_QUALITY;
    opts->include_os_cursor = false;
    opts->wake_display = true;
}

static void init_default_ax_query(FcGuiAxQuery *q) {
    memset(q, 0, sizeof(*q));
    q->mode = FC_AX_MODE_INTERACTIVE;
    q->max_depth = FC_GUI_DEFAULT_AX_DEPTH;
    q->max_nodes = FC_GUI_DEFAULT_AX_NODES;
    q->budget_ms = FC_GUI_DEFAULT_AX_BUDGET_MS;
    q->activate_web_ax = true;
    q->include_offscreen = false;
    q->filter_role = FC_ROLE_UNKNOWN;
}

static bool str_contains_ci_gui(const char *hay, const char *needle) {
    if (!hay || !needle || needle[0] == '\0') return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; p++) {
        size_t i = 0u;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

/* =========================================================================
 * Native OS OCR Lifecycle, Security Guard, Matching, And JSON Helpers
 * ========================================================================= */

void fc_gui_ocr_result_free(FcGuiOcrResult *ocr) {
    if (!ocr) return;
    free(ocr->lines);
    memset(ocr, 0, sizeof(*ocr));
}

static bool is_blocked_ocr_app(const char *app_name, const char *bundle_or_exe) {
    static const char *const kBlockedExact[] = {
        "SecurityAgent",
        "Keychain Access",
        "Passwords",
        "1Password",
        "Bitwarden",
        "KeePassXC",
        "CredentialUIBroker",
        "CoreServicesUIAgent",
        "LocalAuthenticationUIAgent"
    };
    static const char *const kBlockedBundleSubstr[] = {
        "SecurityAgent",
        "keychainaccess",
        "com.apple.Passwords",
        "1password",
        "onepassword",
        "bitwarden",
        "keepassxc",
        "CredentialUIBroker",
        "LocalAuthenticationUIAgent"
    };

    if (app_name && app_name[0] != '\0') {
        for (size_t i = 0u; i < sizeof(kBlockedExact) / sizeof(kBlockedExact[0]); i++) {
            if (strcasecmp(app_name, kBlockedExact[i]) == 0) {
                return true;
            }
        }
        if (str_contains_ci_gui(app_name, "1Password") ||
            str_contains_ci_gui(app_name, "Bitwarden") ||
            str_contains_ci_gui(app_name, "KeePassXC") ||
            str_contains_ci_gui(app_name, "Keychain Access") ||
            str_contains_ci_gui(app_name, "SecurityAgent") ||
            str_contains_ci_gui(app_name, "CredentialUIBroker")) {
            return true;
        }
    }
    if (bundle_or_exe && bundle_or_exe[0] != '\0') {
        for (size_t i = 0u; i < sizeof(kBlockedBundleSubstr) / sizeof(kBlockedBundleSubstr[0]); i++) {
            if (str_contains_ci_gui(bundle_or_exe, kBlockedBundleSubstr[i])) {
                return true;
            }
        }
    }
    return false;
}

static FcGuiStatus check_ocr_window_security(uint32_t target_window_id, FcGuiModalList *out_modals) {
    FcGuiWindowList wins;
    memset(&wins, 0, sizeof(wins));
    if (fc_gui_platform_list_windows(&wins) == FC_GUI_OK) {
        uint32_t check_wid = (target_window_id != 0u) ? target_window_id : wins.active_window_id;
        for (uint32_t i = 0u; i < wins.count && i < FC_GUI_MAX_WINDOWS; i++) {
            const FcGuiWindowInfo *w = &wins.items[i];
            if (check_wid != 0u && w->window_id == check_wid) {
                if (is_blocked_ocr_app(w->app_name, w->bundle_or_exe)) {
                    return FC_GUI_ERR_SECURE_FIELD;
                }
            }
        }
    }
    FcGuiModalList mlist;
    memset(&mlist, 0, sizeof(mlist));
    if (fc_gui_platform_detect_modals(target_window_id, &mlist) == FC_GUI_OK) {
        if (out_modals && out_modals->count == 0u) {
            *out_modals = mlist;
        }
        for (uint32_t i = 0u; i < mlist.count && i < FC_GUI_MAX_MODALS; i++) {
            if (is_blocked_ocr_app(mlist.items[i].app_name, NULL)) {
                return FC_GUI_ERR_SECURE_FIELD;
            }
        }
    }
    return FC_GUI_OK;
}

static void filter_ocr_by_query(FcGuiOcrResult *ocr, const char *query) {
    if (!ocr || !ocr->lines || !query || query[0] == '\0') return;
    uint32_t keep = 0u;
    for (uint32_t i = 0u; i < ocr->count; i++) {
        if (str_contains_ci_gui(ocr->lines[i].text, query)) {
            if (keep != i) {
                ocr->lines[keep] = ocr->lines[i];
            }
            keep++;
        }
    }
    ocr->count = keep;
}

static bool match_ax_tree_by_text(const FcGuiAxTree *tree,
                                  const char *query,
                                  FcGuiRect *out_bounds,
                                  uint32_t *out_idx) {
    if (!tree || !tree->nodes || !query || query[0] == '\0') return false;
    int best_score = 0;
    uint32_t best_idx = 0u;
    for (uint32_t i = 0u; i < tree->count; i++) {
        const FcGuiAxNode *n = &tree->nodes[i];
        if ((n->states & FC_STATE_OFFSCREEN) != 0u ||
            (n->states & FC_STATE_PASSWORD) != 0u ||
            n->role == FC_ROLE_PASSWORD) {
            continue;
        }
        if (!isfinite(n->bounds.x) || !isfinite(n->bounds.y) ||
            !isfinite(n->bounds.w) || !isfinite(n->bounds.h) ||
            n->bounds.w <= 0.0 || n->bounds.h <= 0.0) {
            continue;
        }
        int score = 0;
        if (n->name[0] != '\0' && strcasecmp(n->name, query) == 0) {
            score = n->is_interactive ? 6 : 3;
        } else if (n->name[0] != '\0' && str_contains_ci_gui(n->name, query)) {
            score = n->is_interactive ? 5 : 2;
        } else if (n->value[0] != '\0' && strcasecmp(n->value, query) == 0) {
            score = n->is_interactive ? 4 : 2;
        } else if (n->value[0] != '\0' && str_contains_ci_gui(n->value, query)) {
            score = n->is_interactive ? 3 : 1;
        }
        if (score > best_score) {
            best_score = score;
            best_idx = i;
        }
    }
    if (best_score == 0) return false;
    if (out_bounds) *out_bounds = tree->nodes[best_idx].bounds;
    if (out_idx) *out_idx = best_idx;
    return true;
}

static bool match_ocr_result_by_text(const FcGuiOcrResult *ocr,
                                     const char *query,
                                     FcGuiRect *out_bounds,
                                     uint32_t *out_idx) {
    if (!ocr || !ocr->lines || !query || query[0] == '\0') return false;
    int best_score = 0;
    double best_conf = -1.0;
    uint32_t best_idx = 0u;
    for (uint32_t i = 0u; i < ocr->count; i++) {
        const FcGuiOcrLine *ln = &ocr->lines[i];
        if (ln->text[0] == '\0') continue;
        if (!isfinite(ln->bounds.x) || !isfinite(ln->bounds.y) ||
            !isfinite(ln->bounds.w) || !isfinite(ln->bounds.h) ||
            ln->bounds.w <= 0.0 || ln->bounds.h <= 0.0) {
            continue;
        }
        int score = 0;
        if (strcasecmp(ln->text, query) == 0) {
            score = 2;
        } else if (str_contains_ci_gui(ln->text, query)) {
            score = 1;
        }
        if (score > best_score || (score == best_score && score > 0 && ln->confidence > best_conf)) {
            best_score = score;
            best_conf = ln->confidence;
            best_idx = i;
        }
    }
    if (best_score == 0) return false;
    if (out_bounds) *out_bounds = ocr->lines[best_idx].bounds;
    if (out_idx) *out_idx = best_idx;
    return true;
}

static bool should_run_ocr_fallback(const FcGuiAxTree *opt_tree, bool include_ocr, bool ocr_fallback) {
    if (include_ocr) return true;
    if (!ocr_fallback) return false;
    if (!opt_tree || !opt_tree->nodes) return true;
    uint32_t interactive = 0u;
    for (uint32_t i = 0u; i < opt_tree->count; i++) {
        if (opt_tree->nodes[i].is_interactive) interactive++;
    }
    return interactive <= 3u;
}

static yyjson_mut_val *json_ocr_lines_arr(yyjson_mut_doc *doc, const FcGuiOcrResult *ocr) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    if (!ocr || !ocr->lines) return arr;
    for (uint32_t i = 0u; i < ocr->count; i++) {
        const FcGuiOcrLine *ln = &ocr->lines[i];
        yyjson_mut_val *o = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc, o, "id", ln->id ? ln->id : (i + 1u));
        yyjson_mut_obj_add_strcpy(doc, o, "text", ln->text);
        yyjson_mut_obj_add_val(doc, o, "bounds", json_rect(doc, &ln->bounds));
        yyjson_mut_obj_add_real(doc, o, "confidence", isfinite(ln->confidence) ? ln->confidence : 0.0);
        yyjson_mut_arr_add_val(arr, o);
    }
    return arr;
}

static yyjson_mut_val *json_ocr_obj(yyjson_mut_doc *doc, const FcGuiOcrResult *ocr) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, o, "engine", (ocr && ocr->engine[0]) ? ocr->engine : "none");
    yyjson_mut_obj_add_uint(doc, o, "elapsedMs", ocr ? ocr->elapsed_ms : 0u);
    yyjson_mut_obj_add_uint(doc, o, "count", ocr ? ocr->count : 0u);
    yyjson_mut_obj_add_val(doc, o, "lines", json_ocr_lines_arr(doc, ocr));
    return o;
}

/* OCR unit-test helpers exposed for tests/test_core.c */
bool fc_gui_test_is_blocked_ocr_app(const char *app_name, const char *bundle_or_exe) {
    return is_blocked_ocr_app(app_name, bundle_or_exe);
}

bool fc_gui_test_match_ax_text(const FcGuiAxTree *tree,
                               const char *query,
                               FcGuiRect *out_bounds,
                               uint32_t *out_idx) {
    return match_ax_tree_by_text(tree, query, out_bounds, out_idx);
}

bool fc_gui_test_match_ocr_text(const FcGuiOcrResult *ocr,
                                const char *query,
                                FcGuiRect *out_bounds,
                                uint32_t *out_idx) {
    return match_ocr_result_by_text(ocr, query, out_bounds, out_idx);
}

void fc_gui_test_filter_ocr_query(FcGuiOcrResult *ocr, const char *query) {
    filter_ocr_by_query(ocr, query);
}

bool fc_gui_test_should_run_ocr_fallback(const FcGuiAxTree *opt_tree,
                                         bool include_ocr,
                                         bool ocr_fallback) {
    return should_run_ocr_fallback(opt_tree, include_ocr, ocr_fallback);
}

/* =========================================================================
 * Screenshot Pipeline Helper (Capture -> Crop/Scale -> Hash)
 * ========================================================================= */

static FcGuiStatus capture_and_prepare_frame(const FcGuiCaptureOpts *opts, FcGuiRawFrame *out_frame) {
    memset(out_frame, 0, sizeof(*out_frame));
    if (!fc_gui_platform_available()) {
        return FC_GUI_ERR_UNSUPPORTED;
    }
    if (opts->wake_display) {
        fc_gui_platform_wake_display();
    }

    FcGuiRawFrame raw;
    memset(&raw, 0, sizeof(raw));
    FcGuiStatus st = fc_gui_platform_capture_frame(opts, &raw);
    if (st != FC_GUI_OK) {
        fc_gui_raw_frame_free(&raw);
        return st;
    }

    st = fc_gui_image_crop_and_scale(&raw, opts->has_region, opts->region,
                                     opts->max_width, opts->max_height, out_frame);
    fc_gui_raw_frame_free(&raw);
    return st;
}

static void append_screenshot_headers(HttpResponse *resp,
                                      const char *snap_id,
                                      const FcGuiRawFrame *frame,
                                      double changed_pct,
                                      bool cursor_valid,
                                      double cursor_x,
                                      double cursor_y) {
    (void)snprintf(
        resp->extra_headers, sizeof(resp->extra_headers),
        "Cache-Control: no-store\r\n"
        "ETag: \"%s\"\r\n"
        "X-FC-Snapshot-Id: %s\r\n"
        "X-FC-Frame-Hash: %s\r\n"
        "X-FC-Perceptual-Hash: %s\r\n"
        "X-FC-Changed-Pct: %.2f\r\n"
        "X-FC-Origin-X: %.2f\r\n"
        "X-FC-Origin-Y: %.2f\r\n"
        "X-FC-Source-W: %.2f\r\n"
        "X-FC-Source-H: %.2f\r\n"
        "X-FC-Image-W: %u\r\n"
        "X-FC-Image-H: %u\r\n"
        "X-FC-Dpi-Scale: %.3f\r\n"
        "X-FC-Window-Id: %u\r\n"
        "X-FC-Display-Id: %u\r\n"
        "X-FC-Cursor-X: %.2f\r\n"
        "X-FC-Cursor-Y: %.2f\r\n",
        frame->exact_hash_hex,
        snap_id ? snap_id : "",
        frame->exact_hash_hex,
        frame->dhash_hex,
        changed_pct,
        frame->transform.origin_x,
        frame->transform.origin_y,
        frame->transform.source_w,
        frame->transform.source_h,
        frame->transform.image_w,
        frame->transform.image_h,
        frame->transform.dpi_scale,
        frame->transform.window_id,
        frame->transform.display_id,
        cursor_valid ? cursor_x : 0.0,
        cursor_valid ? cursor_y : 0.0
    );
}

/* =========================================================================
 * Endpoint 1: GET /api/gui/status
 * ========================================================================= */

void handle_gui_status_get(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    (void)req;
    if (!hub || !resp) return;
    (void)hub_gui(hub);

    bool avail = fc_gui_platform_available();
    bool perm_screen = false;
    bool perm_ax = false;
    fc_gui_platform_get_permissions(&perm_screen, &perm_ax);

    double cx = 0.0, cy = 0.0;
    bool cursor_valid = avail && fc_gui_platform_get_cursor_host(&cx, &cy);

    FcGuiDisplayList displays;
    memset(&displays, 0, sizeof(displays));
    FcGuiWindowList windows;
    memset(&windows, 0, sizeof(windows));
    FcGuiModalList modals;
    memset(&modals, 0, sizeof(modals));

    if (avail) {
        (void)fc_gui_platform_list_displays(&displays);
        (void)fc_gui_platform_list_windows(&windows);
        (void)fc_gui_platform_detect_modals(windows.active_window_id, &modals);
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        gui_set_error(resp, FC_GUI_ERR_NOMEM, "Out Of Memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_uint(doc, root, "apiVersion", FC_GUI_API_VERSION);
    yyjson_mut_obj_add_str(doc, root, "platform", gui_platform_str());
    yyjson_mut_obj_add_str(doc, root, "coordSpace", fc_gui_platform_coord_space_name());
    yyjson_mut_obj_add_bool(doc, root, "available", avail);

    yyjson_mut_val *perms = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, perms, "screenRecording", perm_screen);
    yyjson_mut_obj_add_bool(doc, perms, "accessibility", perm_ax);
    yyjson_mut_obj_add_val(doc, root, "permissions", perms);

    yyjson_mut_val *cur = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_real(doc, cur, "x", cx);
    yyjson_mut_obj_add_real(doc, cur, "y", cy);
    yyjson_mut_obj_add_bool(doc, cur, "valid", cursor_valid);
    yyjson_mut_obj_add_val(doc, root, "cursor", cur);

    yyjson_mut_obj_add_uint(doc, root, "activeWindowId", windows.active_window_id);
    yyjson_mut_obj_add_val(doc, root, "modals", json_modals_arr(doc, &modals));
    yyjson_mut_obj_add_val(doc, root, "displays", json_displays_arr(doc, &displays));

    gui_set_json_resp(resp, 200, doc);
}

/* =========================================================================
 * Endpoint 2: GET /api/gui/displays
 * ========================================================================= */

void handle_gui_displays_get(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    (void)req;
    if (!hub || !resp) return;
    (void)hub_gui(hub);

    FcGuiDisplayList list;
    memset(&list, 0, sizeof(list));
    FcGuiStatus st = fc_gui_platform_list_displays(&list);
    if (st != FC_GUI_OK) {
        gui_set_error(resp, st, "Displays Unavailable On This Host", NULL, NULL);
        return;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        gui_set_error(resp, FC_GUI_ERR_NOMEM, "Out Of Memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_strcpy(doc, root, "coordSpace",
                              list.coord_space_name[0] ? list.coord_space_name : fc_gui_platform_coord_space_name());
    yyjson_mut_obj_add_val(doc, root, "virtualBounds", json_rect(doc, &list.virtual_bounds));
    yyjson_mut_obj_add_val(doc, root, "displays", json_displays_arr(doc, &list));

    gui_set_json_resp(resp, 200, doc);
}

/* =========================================================================
 * Endpoint 3: GET /api/gui/windows
 * ========================================================================= */

void handle_gui_windows_get(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    (void)req;
    if (!hub || !resp) return;
    (void)hub_gui(hub);

    FcGuiWindowList list;
    memset(&list, 0, sizeof(list));
    FcGuiStatus st = fc_gui_platform_list_windows(&list);
    if (st != FC_GUI_OK) {
        gui_set_error(resp, st, "Windows Unavailable On This Host", NULL, NULL);
        return;
    }

    FcGuiModalList modals;
    memset(&modals, 0, sizeof(modals));
    (void)fc_gui_platform_detect_modals(list.active_window_id, &modals);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        gui_set_error(resp, FC_GUI_ERR_NOMEM, "Out Of Memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_uint(doc, root, "activeWindowId", list.active_window_id);
    yyjson_mut_obj_add_int(doc, root, "activePid", list.active_pid);

    yyjson_mut_val *warr = yyjson_mut_arr(doc);
    for (uint32_t i = 0u; i < list.count && i < FC_GUI_MAX_WINDOWS; i++) {
        yyjson_mut_arr_add_val(warr, json_window_obj(doc, &list.items[i]));
    }
    yyjson_mut_obj_add_val(doc, root, "windows", warr);
    yyjson_mut_obj_add_val(doc, root, "modals", json_modals_arr(doc, &modals));

    gui_set_json_resp(resp, 200, doc);
}

/* =========================================================================
 * Endpoint 4: GET /api/gui/screenshot
 * ========================================================================= */

void handle_gui_screenshot_get(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (!hub || !req || !resp) return;
    FcGuiEngine *eng = hub_gui(hub);
    if (!eng) {
        gui_set_error(resp, FC_GUI_ERR_UNSUPPORTED, "GUI Engine Unavailable", NULL, NULL);
        return;
    }

    FcGuiCaptureOpts cap;
    init_default_capture_opts(&cap);
    FcGuiOverlayOpts ov;
    memset(&ov, 0, sizeof(ov));
    ov.grid_space = FC_GUI_SPACE_IMAGE;

    char qbuf[128];
    if (query_get(req->query, "format", qbuf, sizeof(qbuf))) {
        cap.format = parse_img_format(qbuf);
    }
    if (query_get(req->query, "quality", qbuf, sizeof(qbuf))) {
        cap.jpeg_quality = (uint8_t)parse_u32_clamped(qbuf, FC_GUI_DEFAULT_JPEG_QUALITY, 1u, 100u);
    }

    bool explicit_max_width = false;
    if (query_get(req->query, "maxWidth", qbuf, sizeof(qbuf))) {
        explicit_max_width = true;
        uint32_t mw = parse_u32_clamped(qbuf, FC_GUI_DEFAULT_MAX_WIDTH, 0u, FC_GUI_MAX_IMAGE_DIM);
        if (mw > 0u && mw < 64u) mw = 64u;
        cap.max_width = mw;
    }
    if (query_get(req->query, "maxHeight", qbuf, sizeof(qbuf))) {
        uint32_t mh = parse_u32_clamped(qbuf, 0u, 0u, FC_GUI_MAX_IMAGE_DIM);
        if (mh > 0u && mh < 64u) mh = 64u;
        cap.max_height = mh;
    }

    if (query_get(req->query, "displayId", qbuf, sizeof(qbuf))) {
        if (strcasecmp(qbuf, "all") == 0) {
            cap.target = FC_CAP_ALL_DISPLAYS;
        } else if (strcasecmp(qbuf, "primary") == 0) {
            cap.target = FC_CAP_PRIMARY_DISPLAY;
        } else {
            cap.target = FC_CAP_DISPLAY_ID;
            cap.display_id = parse_u32_clamped(qbuf, 0u, 0u, UINT32_MAX);
        }
    }
    if (query_get(req->query, "windowId", qbuf, sizeof(qbuf))) {
        uint32_t wid = parse_u32_clamped(qbuf, 0u, 0u, UINT32_MAX);
        if (wid > 0u) {
            cap.target = FC_CAP_WINDOW;
            cap.window_id = wid;
        }
    }

    if (query_get(req->query, "region", qbuf, sizeof(qbuf))) {
        if (!parse_region_csv(qbuf, &cap.region)) {
            gui_set_error(resp, FC_GUI_ERR_INVALID, "Invalid Region Format (Expected x,y,w,h)", NULL, NULL);
            return;
        }
        cap.has_region = true;
        if (!explicit_max_width) {
            cap.max_width = 0u; /* Native 1:1 crop unless maxWidth explicitly requested */
        }
    }

    char zoom_ref[FC_GUI_REF_CAP] = "";
    char zoom_snap[FC_GUI_SNAP_ID_CAP] = "";
    if (query_get(req->query, "zoomRef", zoom_ref, sizeof(zoom_ref)) && zoom_ref[0] != '\0') {
        (void)query_get(req->query, "snapshotId", zoom_snap, sizeof(zoom_snap));
        double pad = 24.0;
        if (query_get(req->query, "pad", qbuf, sizeof(qbuf))) {
            double p = 24.0;
            if (parse_double_strict(qbuf, &p) && p >= 0.0 && p <= 512.0) {
                pad = p;
            }
        }
        FcGuiSnapshotSlot *slot = engine_pin_snapshot(eng, zoom_snap, true, false);
        if (!slot) {
            gui_set_error(resp, FC_GUI_ERR_SNAPSHOT_EXPIRED,
                          "Snapshot Expired Or Not Found For zoomRef", zoom_snap, NULL);
            return;
        }
        bool found_ref = false;
        FcGuiRect r = {0.0, 0.0, 0.0, 0.0};
        uint32_t snap_wid = slot->ax_tree.window_id;
        for (uint32_t i = 0u; i < slot->ax_tree.count; i++) {
            if (strcmp(slot->ax_tree.nodes[i].ref, zoom_ref) == 0) {
                r = slot->ax_tree.nodes[i].bounds;
                found_ref = true;
                break;
            }
        }
        engine_unpin_snapshot(eng, slot);
        if (!found_ref || r.w <= 0.0 || r.h <= 0.0) {
            gui_set_error(resp, FC_GUI_ERR_STALE_REF,
                          "Element Ref Not Found In Snapshot", zoom_snap, NULL);
            return;
        }
        cap.has_region = true;
        cap.region.x = r.x - pad;
        cap.region.y = r.y - pad;
        cap.region.w = r.w + pad * 2.0;
        cap.region.h = r.h + pad * 2.0;
        if (cap.window_id == 0u && snap_wid != 0u) {
            cap.target = FC_CAP_WINDOW;
            cap.window_id = snap_wid;
        }
        if (!explicit_max_width) {
            cap.max_width = 0u;
        }
    }

    if (query_get(req->query, "grid", qbuf, sizeof(qbuf))) {
        ov.draw_grid = parse_bool_str(qbuf, false);
    }
    if (query_get(req->query, "gridStep", qbuf, sizeof(qbuf))) {
        ov.grid_step = parse_u32_clamped(qbuf, 0u, 0u, 1024u);
    }
    if (query_get(req->query, "gridSpace", qbuf, sizeof(qbuf))) {
        ov.grid_space = parse_coord_space(qbuf, FC_GUI_SPACE_IMAGE);
    }
    if (query_get(req->query, "som", qbuf, sizeof(qbuf))) {
        ov.draw_som = parse_bool_str(qbuf, false);
    }
    if (query_get(req->query, "cursor", qbuf, sizeof(qbuf))) {
        ov.draw_cursor = parse_bool_str(qbuf, false);
    }

    bool if_changed = false;
    if (query_get(req->query, "ifChanged", qbuf, sizeof(qbuf))) {
        if_changed = parse_bool_str(qbuf, false);
    }
    char since_hash[FC_GUI_HASH_HEX_CAP] = "";
    (void)query_get(req->query, "sinceHash", since_hash, sizeof(since_hash));
    uint32_t dhash_thresh = 2u;
    if (query_get(req->query, "dhashThreshold", qbuf, sizeof(qbuf))) {
        dhash_thresh = parse_u32_clamped(qbuf, 2u, 0u, 64u);
    }

    double cur_x = 0.0, cur_y = 0.0;
    bool cur_valid = fc_gui_platform_get_cursor_host(&cur_x, &cur_y);
    ov.cursor_host_x = cur_x;
    ov.cursor_host_y = cur_y;
    ov.cursor_valid = cur_valid;

    /* Capture clean frame */
    FcGuiRawFrame frame;
    FcGuiStatus st = capture_and_prepare_frame(&cap, &frame);
    if (st != FC_GUI_OK) {
        gui_set_error(resp, st, "Screenshot Capture Failed", NULL, NULL);
        return;
    }

    /* Check conditional unchanged short-circuit BEFORE diff copy, overlays, or encoding */
    bool unchanged = false;
    if (req->if_none_match[0] != '\0' && fc_gui_etag_matches(req->if_none_match, frame.exact_hash_hex)) {
        unchanged = true;
    } else if (since_hash[0] != '\0') {
        if (strcasecmp(since_hash, frame.exact_hash_hex) == 0) {
            unchanged = true;
        } else if (if_changed) {
            uint64_t prev_dh = 0u;
            if (engine_find_hash_dhash(eng, since_hash, &prev_dh) &&
                fc_gui_dhash_distance(prev_dh, frame.dhash) <= dhash_thresh) {
                unchanged = true;
            }
        }
    }

    FcGuiFrameDiff diff;
    memset(&diff, 0, sizeof(diff));
    if (!unchanged) {
        engine_diff_and_update_last_frame(eng, &frame, &diff);
        if (if_changed && since_hash[0] == '\0' && diff.compared) {
            if (!diff.changed || diff.dhash_distance <= dhash_thresh) {
                unchanged = true;
            }
        }
    }

    if (unchanged) {
        resp->status = 304;
        resp->content_type[0] = '\0';
        (void)snprintf(
            resp->extra_headers, sizeof(resp->extra_headers),
            "Cache-Control: no-store\r\n"
            "ETag: \"%s\"\r\n"
            "X-FC-Frame-Hash: %s\r\n"
            "X-FC-Perceptual-Hash: %s\r\n"
            "X-FC-Changed-Pct: 0.0\r\n",
            frame.exact_hash_hex,
            frame.exact_hash_hex,
            frame.dhash_hex
        );
        resp->body = NULL;
        resp->body_len = 0u;
        resp->owns_body = false;
        fc_gui_raw_frame_free(&frame);
        return;
    }

    /* Synchronized AX snapshot when SoM requested */
    FcGuiAxTree som_tree;
    memset(&som_tree, 0, sizeof(som_tree));
    bool have_som_tree = false;
    if (ov.draw_som) {
        FcGuiAxQuery axq;
        init_default_ax_query(&axq);
        axq.window_id = cap.window_id;
        if (fc_gui_platform_ax_snapshot(&axq, &som_tree) == FC_GUI_OK) {
            normalize_ax_tree(&som_tree);
            have_som_tree = true;
        } else {
            fc_gui_ax_tree_free(&som_tree);
        }
    }

    if (ov.draw_grid || (ov.draw_som && have_som_tree) || ov.draw_cursor) {
        fc_gui_image_draw_overlays(&frame, &ov, have_som_tree ? &som_tree : NULL);
    }

    char snap_id[FC_GUI_SNAP_ID_CAP] = "";
    (void)engine_store_snapshot(eng, &frame.transform, frame.exact_hash, frame.dhash,
                                frame.exact_hash_hex, frame.dhash_hex,
                                have_som_tree ? &som_tree : NULL, snap_id);
    if (have_som_tree) {
        /* If store failed, free any remaining tree */
        fc_gui_ax_tree_free(&som_tree);
    }

    FcGuiEncodedImage encoded;
    memset(&encoded, 0, sizeof(encoded));
    st = fc_gui_platform_encode_image(frame.bgra, frame.width, frame.height, frame.stride,
                                      cap.format, cap.jpeg_quality, &encoded);
    if (st != FC_GUI_OK) {
        fc_gui_encoded_image_free(&encoded);
        fc_gui_raw_frame_free(&frame);
        gui_set_error(resp, st, "Image Encoding Failed", snap_id, NULL);
        return;
    }

    resp->status = 200;
    (void)snprintf(resp->content_type, sizeof(resp->content_type), "%s",
                   encoded.mime_type ? encoded.mime_type
                                     : (cap.format == FC_IMG_PNG ? "image/png" : "image/jpeg"));
    append_screenshot_headers(resp, snap_id, &frame, diff.compared ? diff.changed_pct : 0.0,
                              cur_valid, cur_x, cur_y);
    resp->body = encoded.bytes;
    resp->body_len = encoded.len;
    resp->owns_body = true;

    fc_gui_raw_frame_free(&frame);
}

/* =========================================================================
 * Endpoint 5: GET /api/gui/ax
 * ========================================================================= */

void handle_gui_ax_get(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (!hub || !req || !resp) return;
    FcGuiEngine *eng = hub_gui(hub);
    if (!eng) {
        gui_set_error(resp, FC_GUI_ERR_UNSUPPORTED, "GUI Engine Unavailable", NULL, NULL);
        return;
    }
    if (!fc_gui_platform_available()) {
        gui_set_error(resp, FC_GUI_ERR_UNSUPPORTED, "GUI Automation Unavailable On This Host", NULL, NULL);
        return;
    }

    FcGuiAxQuery q;
    init_default_ax_query(&q);

    char qbuf[128];
    if (query_get(req->query, "windowId", qbuf, sizeof(qbuf))) {
        q.window_id = parse_u32_clamped(qbuf, 0u, 0u, UINT32_MAX);
    }
    if (query_get(req->query, "pid", qbuf, sizeof(qbuf))) {
        q.pid = (int32_t)parse_u32_clamped(qbuf, 0u, 0u, (uint32_t)INT32_MAX);
    }
    if (query_get(req->query, "mode", qbuf, sizeof(qbuf))) {
        q.mode = parse_ax_mode(qbuf);
    }
    if (query_get(req->query, "depth", qbuf, sizeof(qbuf))) {
        q.max_depth = parse_u32_clamped(qbuf, FC_GUI_DEFAULT_AX_DEPTH, 1u, FC_GUI_MAX_AX_DEPTH);
    }
    if (query_get(req->query, "maxNodes", qbuf, sizeof(qbuf))) {
        q.max_nodes = parse_u32_clamped(qbuf, FC_GUI_DEFAULT_AX_NODES, 1u, FC_GUI_MAX_AX_NODES);
    }
    if (query_get(req->query, "budgetMs", qbuf, sizeof(qbuf))) {
        q.budget_ms = parse_u32_clamped(qbuf, FC_GUI_DEFAULT_AX_BUDGET_MS, 50u, FC_GUI_MAX_AX_BUDGET_MS);
    }
    if (query_get(req->query, "query", qbuf, sizeof(qbuf))) {
        (void)snprintf(q.name_contains, sizeof(q.name_contains), "%s", qbuf);
    }
    if (query_get(req->query, "role", qbuf, sizeof(qbuf))) {
        q.filter_role = fc_gui_role_from_str(qbuf);
    }
    if (query_get(req->query, "identifier", qbuf, sizeof(qbuf))) {
        (void)snprintf(q.identifier, sizeof(q.identifier), "%s", qbuf);
    }
    if (query_get(req->query, "activateWebAx", qbuf, sizeof(qbuf))) {
        q.activate_web_ax = parse_bool_str(qbuf, true);
    }
    if (query_get(req->query, "includeOffscreen", qbuf, sizeof(qbuf))) {
        q.include_offscreen = parse_bool_str(qbuf, false);
    }
    bool compact_only = false;
    if (query_get(req->query, "format", qbuf, sizeof(qbuf))) {
        compact_only = (strcasecmp(qbuf, "compact") == 0);
    }

    FcGuiAxTree tree;
    memset(&tree, 0, sizeof(tree));
    FcGuiStatus st = fc_gui_platform_ax_snapshot(&q, &tree);
    if (st != FC_GUI_OK) {
        fc_gui_ax_tree_free(&tree);
        gui_set_error(resp, st, "Accessibility Snapshot Failed", NULL, NULL);
        return;
    }
    normalize_ax_tree(&tree);

    char snap_id[FC_GUI_SNAP_ID_CAP] = "";
    if (!engine_store_snapshot(eng, NULL, 0u, 0u, NULL, NULL, &tree, snap_id)) {
        fc_gui_ax_tree_free(&tree);
        gui_set_error(resp, FC_GUI_ERR_BUSY, "Snapshot Registry Saturated", NULL, NULL);
        return;
    }

    FcGuiSnapshotSlot *slot = engine_pin_snapshot(eng, snap_id, true, false);
    if (!slot) {
        gui_set_error(resp, FC_GUI_ERR_SNAPSHOT_EXPIRED, "Snapshot Evicted", snap_id, NULL);
        return;
    }

    const FcGuiAxTree *t = &slot->ax_tree;
    size_t compact_len = 0u;
    char *compact_txt = fc_gui_ax_format_compact(t, &compact_len);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        free(compact_txt);
        engine_unpin_snapshot(eng, slot);
        gui_set_error(resp, FC_GUI_ERR_NOMEM, "Out Of Memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_strcpy(doc, root, "snapshotId", t->snapshot_id);
    yyjson_mut_obj_add_uint(doc, root, "windowId", t->window_id);
    yyjson_mut_obj_add_int(doc, root, "pid", t->pid);
    yyjson_mut_obj_add_strcpy(doc, root, "appName", t->app_name);
    yyjson_mut_obj_add_strcpy(doc, root, "windowTitle", t->window_title);
    yyjson_mut_obj_add_val(doc, root, "windowBounds", json_rect(doc, &t->window_bounds));
    yyjson_mut_obj_add_bool(doc, root, "truncated", t->truncated);
    yyjson_mut_obj_add_bool(doc, root, "budgetExceeded", t->budget_exceeded);
    yyjson_mut_obj_add_bool(doc, root, "webAxActivated", t->web_ax_activated);
    yyjson_mut_obj_add_uint(doc, root, "elapsedMs", t->elapsed_ms);
    yyjson_mut_obj_add_uint(doc, root, "nodeCount", t->count);
    yyjson_mut_obj_add_val(doc, root, "modals", json_modals_arr(doc, &t->modals));
    yyjson_mut_obj_add_strncpy(doc, root, "compactText",
                               compact_txt ? compact_txt : "", compact_txt ? compact_len : 0u);

    if (!compact_only) {
        yyjson_mut_val *narr = yyjson_mut_arr(doc);
        for (uint32_t i = 0u; i < t->count; i++) {
            yyjson_mut_arr_add_val(narr, json_ax_node(doc, t, &t->nodes[i]));
        }
        yyjson_mut_obj_add_val(doc, root, "nodes", narr);
    }

    free(compact_txt);
    engine_unpin_snapshot(eng, slot);
    gui_set_json_resp(resp, 200, doc);
}

/* =========================================================================
 * Endpoint 5b: GET /api/gui/ocr (Native OS OCR: Apple Vision / Windows OCR)
 * ========================================================================= */

void handle_gui_ocr_get(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (!hub || !req || !resp) return;
    FcGuiEngine *eng = hub_gui(hub);
    if (!eng) {
        gui_set_error(resp, FC_GUI_ERR_UNSUPPORTED, "GUI Engine Unavailable", NULL, NULL);
        return;
    }
    if (!fc_gui_platform_available()) {
        gui_set_error(resp, FC_GUI_ERR_UNSUPPORTED, "GUI Automation Unavailable On This Host", NULL, NULL);
        return;
    }

    FcGuiCaptureOpts cap;
    init_default_capture_opts(&cap);
    cap.max_width = 0u; /* Native resolution for crisp small-font OCR */

    char qbuf[256];
    if (query_get(req->query, "displayId", qbuf, sizeof(qbuf))) {
        if (strcasecmp(qbuf, "all") == 0) {
            cap.target = FC_CAP_ALL_DISPLAYS;
        } else if (strcasecmp(qbuf, "primary") == 0) {
            cap.target = FC_CAP_PRIMARY_DISPLAY;
        } else {
            cap.target = FC_CAP_DISPLAY_ID;
            cap.display_id = parse_u32_clamped(qbuf, 0u, 0u, UINT32_MAX);
        }
    }
    if (query_get(req->query, "windowId", qbuf, sizeof(qbuf))) {
        uint32_t wid = parse_u32_clamped(qbuf, 0u, 0u, UINT32_MAX);
        if (wid > 0u) {
            cap.target = FC_CAP_WINDOW;
            cap.window_id = wid;
        }
    }
    if (query_get(req->query, "region", qbuf, sizeof(qbuf))) {
        if (!parse_region_csv(qbuf, &cap.region)) {
            gui_set_error(resp, FC_GUI_ERR_INVALID, "Invalid Region Format (Expected x,y,w,h)", NULL, NULL);
            return;
        }
        cap.has_region = true;
    }

    bool accurate = false;
    if (query_get(req->query, "accurate", qbuf, sizeof(qbuf))) {
        accurate = parse_bool_str(qbuf, false);
    }
    char lang[32] = "";
    (void)query_get(req->query, "lang", lang, sizeof(lang));
    char query_sub[128] = "";
    (void)query_get(req->query, "query", query_sub, sizeof(query_sub));

    /* Fail closed on blocked password/security apps before reading any pixels */
    FcGuiModalList modals;
    memset(&modals, 0, sizeof(modals));
    FcGuiStatus sec_st = check_ocr_window_security(cap.window_id, &modals);
    if (sec_st != FC_GUI_OK) {
        gui_set_error(resp, sec_st, "OCR Blocked On Secure Or Password Application", NULL, &modals);
        return;
    }

    FcGuiRawFrame frame;
    FcGuiStatus st = capture_and_prepare_frame(&cap, &frame);
    if (st != FC_GUI_OK) {
        gui_set_error(resp, st, "OCR Frame Capture Failed", NULL, &modals);
        return;
    }

    FcGuiOcrResult ocr;
    memset(&ocr, 0, sizeof(ocr));
    st = fc_gui_platform_ocr(&frame, accurate, lang[0] ? lang : NULL, &ocr);
    if (st != FC_GUI_OK) {
        fc_gui_ocr_result_free(&ocr);
        fc_gui_raw_frame_free(&frame);
        gui_set_error(resp, st, "Native OS OCR Failed", NULL, &modals);
        return;
    }

    filter_ocr_by_query(&ocr, query_sub);

    char snap_id[FC_GUI_SNAP_ID_CAP] = "";
    (void)engine_store_snapshot(eng, &frame.transform, frame.exact_hash, frame.dhash,
                                frame.exact_hash_hex, frame.dhash_hex, NULL, snap_id);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        fc_gui_ocr_result_free(&ocr);
        fc_gui_raw_frame_free(&frame);
        gui_set_error(resp, FC_GUI_ERR_NOMEM, "Out Of Memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_strcpy(doc, root, "snapshotId", snap_id);
    yyjson_mut_obj_add_uint(doc, root, "windowId", frame.transform.window_id);
    yyjson_mut_obj_add_uint(doc, root, "displayId", frame.transform.display_id);
    yyjson_mut_obj_add_strcpy(doc, root, "engine", ocr.engine[0] ? ocr.engine : "none");
    yyjson_mut_obj_add_uint(doc, root, "elapsedMs", ocr.elapsed_ms);
    yyjson_mut_obj_add_uint(doc, root, "count", ocr.count);
    yyjson_mut_obj_add_val(doc, root, "transform", json_transform(doc, &frame.transform));
    yyjson_mut_obj_add_val(doc, root, "lines", json_ocr_lines_arr(doc, &ocr));

    fc_gui_ocr_result_free(&ocr);
    fc_gui_raw_frame_free(&frame);
    gui_set_json_resp(resp, 200, doc);
}

/* =========================================================================
 * Endpoint 6: GET /api/gui/inspect
 * ========================================================================= */

void handle_gui_inspect_get(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (!hub || !req || !resp) return;
    FcGuiEngine *eng = hub_gui(hub);
    if (!eng) {
        gui_set_error(resp, FC_GUI_ERR_UNSUPPORTED, "GUI Engine Unavailable", NULL, NULL);
        return;
    }

    char qx[64] = "", qy[64] = "", qbuf[128] = "";
    double in_x = 0.0, in_y = 0.0;
    if (!query_get(req->query, "x", qx, sizeof(qx)) || !parse_double_strict(qx, &in_x) ||
        !query_get(req->query, "y", qy, sizeof(qy)) || !parse_double_strict(qy, &in_y)) {
        gui_set_error(resp, FC_GUI_ERR_INVALID, "Missing Or Invalid x, y Coordinates", NULL, NULL);
        return;
    }

    FcGuiCoordSpace space = FC_GUI_SPACE_HOST;
    if (query_get(req->query, "space", qbuf, sizeof(qbuf))) {
        space = parse_coord_space(qbuf, FC_GUI_SPACE_HOST);
    }

    char snap_id[FC_GUI_SNAP_ID_CAP] = "";
    (void)query_get(req->query, "snapshotId", snap_id, sizeof(snap_id));

    double host_x = in_x, host_y = in_y;
    if (space != FC_GUI_SPACE_HOST) {
        FcGuiSnapshotSlot *slot = engine_pin_snapshot(eng, snap_id, false, true);
        if (!slot) {
            gui_set_error(resp, FC_GUI_ERR_SNAPSHOT_EXPIRED,
                          "Snapshot Expired Or Not Found For Coordinate Transform", snap_id, NULL);
            return;
        }
        bool mapped = fc_gui_transform_to_host(&slot->transform, space, in_x, in_y, &host_x, &host_y);
        engine_unpin_snapshot(eng, slot);
        if (!mapped) {
            gui_set_error(resp, FC_GUI_ERR_INVALID, "Coordinate Transform Failed", snap_id, NULL);
            return;
        }
    }

    bool want_crop = false;
    if (query_get(req->query, "crop", qbuf, sizeof(qbuf))) {
        want_crop = parse_bool_str(qbuf, false);
    }
    double pad = 48.0;
    if (query_get(req->query, "pad", qbuf, sizeof(qbuf))) {
        double p = 48.0;
        if (parse_double_strict(qbuf, &p) && p >= 0.0 && p <= 512.0) pad = p;
    }

    FcGuiAxNode node;
    memset(&node, 0, sizeof(node));
    uint32_t wid = 0u;
    FcGuiStatus st = fc_gui_platform_ax_at_point(host_x, host_y, &node, &wid);
    if (st != FC_GUI_OK) {
        if (node.platform_ref) fc_gui_platform_ax_release_ref(node.platform_ref);
        gui_set_error(resp, st, "Accessibility Hit-Test Failed", snap_id, NULL);
        return;
    }
    enforce_node_redaction(&node);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        if (node.platform_ref) fc_gui_platform_ax_release_ref(node.platform_ref);
        gui_set_error(resp, FC_GUI_ERR_NOMEM, "Out Of Memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);

    yyjson_mut_val *hpt = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_real(doc, hpt, "x", host_x);
    yyjson_mut_obj_add_real(doc, hpt, "y", host_y);
    yyjson_mut_obj_add_val(doc, root, "hostPoint", hpt);
    yyjson_mut_obj_add_uint(doc, root, "windowId", wid);
    yyjson_mut_obj_add_val(doc, root, "node", json_ax_node(doc, NULL, &node));

    if (want_crop) {
        FcGuiCaptureOpts cap;
        init_default_capture_opts(&cap);
        cap.target = (wid != 0u) ? FC_CAP_WINDOW : FC_CAP_ALL_DISPLAYS;
        cap.window_id = wid;
        cap.format = FC_IMG_PNG;
        cap.max_width = 0u;
        cap.has_region = true;
        if (node.bounds.w > 0.0 && node.bounds.h > 0.0) {
            cap.region.x = node.bounds.x - pad;
            cap.region.y = node.bounds.y - pad;
            cap.region.w = node.bounds.w + pad * 2.0;
            cap.region.h = node.bounds.h + pad * 2.0;
        } else {
            cap.region.x = host_x - pad;
            cap.region.y = host_y - pad;
            cap.region.w = pad * 2.0;
            cap.region.h = pad * 2.0;
        }

        FcGuiRawFrame cframe;
        if (capture_and_prepare_frame(&cap, &cframe) == FC_GUI_OK) {
            FcGuiEncodedImage enc;
            memset(&enc, 0, sizeof(enc));
            if (fc_gui_platform_encode_image(cframe.bgra, cframe.width, cframe.height,
                                             cframe.stride, FC_IMG_PNG, 100u, &enc) == FC_GUI_OK) {
                size_t b64_len = 0u;
                char *b64 = gui_base64_encode(enc.bytes, enc.len, &b64_len);
                if (b64) {
                    yyjson_mut_obj_add_strncpy(doc, root, "cropImageBase64", b64, b64_len);
                    yyjson_mut_obj_add_str(doc, root, "cropMimeType",
                                           enc.mime_type ? enc.mime_type : "image/png");
                    yyjson_mut_obj_add_val(doc, root, "cropTransform", json_transform(doc, &cframe.transform));
                    free(b64);
                }
                fc_gui_encoded_image_free(&enc);
            }
            fc_gui_raw_frame_free(&cframe);
        }
    }

    if (node.platform_ref) {
        fc_gui_platform_ax_release_ref(node.platform_ref);
    }
    gui_set_json_resp(resp, 200, doc);
}

/* =========================================================================
 * Endpoint 7: POST /api/gui/observe (Single-RTT Screenshot + AX + Diff)
 * ========================================================================= */

static void append_ax_block(yyjson_mut_doc *doc,
                            yyjson_mut_val *parent,
                            const FcGuiAxTree *tree,
                            bool compact_only) {
    yyjson_mut_val *axo = yyjson_mut_obj(doc);
    size_t clen = 0u;
    char *ctxt = fc_gui_ax_format_compact(tree, &clen);
    yyjson_mut_obj_add_strncpy(doc, axo, "compactText", ctxt ? ctxt : "", ctxt ? clen : 0u);
    free(ctxt);
    yyjson_mut_obj_add_uint(doc, axo, "nodeCount", tree->count);
    yyjson_mut_obj_add_bool(doc, axo, "truncated", tree->truncated);
    yyjson_mut_obj_add_bool(doc, axo, "budgetExceeded", tree->budget_exceeded);
    yyjson_mut_obj_add_bool(doc, axo, "webAxActivated", tree->web_ax_activated);
    yyjson_mut_obj_add_uint(doc, axo, "elapsedMs", tree->elapsed_ms);
    if (!compact_only) {
        yyjson_mut_val *narr = yyjson_mut_arr(doc);
        for (uint32_t i = 0u; i < tree->count; i++) {
            yyjson_mut_arr_add_val(narr, json_ax_node(doc, tree, &tree->nodes[i]));
        }
        yyjson_mut_obj_add_val(doc, axo, "nodes", narr);
    }
    yyjson_mut_obj_add_val(doc, parent, "ax", axo);
}

void handle_gui_observe_post(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (!hub || !req || !resp) return;
    FcGuiEngine *eng = hub_gui(hub);
    if (!eng) {
        gui_set_error(resp, FC_GUI_ERR_UNSUPPORTED, "GUI Engine Unavailable", NULL, NULL);
        return;
    }
    if (!fc_gui_platform_available()) {
        gui_set_error(resp, FC_GUI_ERR_UNSUPPORTED, "GUI Automation Unavailable On This Host", NULL, NULL);
        return;
    }

    FcGuiCaptureOpts cap;
    init_default_capture_opts(&cap);
    FcGuiAxQuery axq;
    init_default_ax_query(&axq);
    FcGuiOverlayOpts ov;
    memset(&ov, 0, sizeof(ov));
    ov.grid_space = FC_GUI_SPACE_IMAGE;

    bool include_screenshot = true;
    bool include_ax = true;
    bool ax_compact = true;
    bool include_ocr = false;
    bool ocr_fallback = false;
    bool ocr_accurate = false;
    char ocr_lang[32] = "";
    bool skip_if_unchanged = false;
    char since_hash[FC_GUI_HASH_HEX_CAP] = "";
    uint32_t dhash_thresh = 2u;

    if (req->body && req->body_len > 0u) {
        if (req->body_len > FC_GUI_MAX_BODY_BYTES) {
            gui_set_error(resp, FC_GUI_ERR_INVALID, "Request Body Too Large", NULL, NULL);
            return;
        }
        yyjson_doc *idoc = yyjson_read((const char *)req->body, req->body_len, 0);
        if (!idoc) {
            gui_set_error(resp, FC_GUI_ERR_INVALID, "Invalid JSON", NULL, NULL);
            return;
        }
        yyjson_val *r = yyjson_doc_get_root(idoc);
        if (!r || !yyjson_is_obj(r)) {
            yyjson_doc_free(idoc);
            gui_set_error(resp, FC_GUI_ERR_INVALID, "Expected JSON Object", NULL, NULL);
            return;
        }

        yyjson_val *v = NULL;
        if ((v = yyjson_obj_get(r, "windowId")) && yyjson_is_uint(v)) {
            uint32_t wid = (uint32_t)yyjson_get_uint(v);
            if (wid > 0u) {
                cap.target = FC_CAP_WINDOW;
                cap.window_id = wid;
                axq.window_id = wid;
            }
        }
        if ((v = yyjson_obj_get(r, "displayId")) != NULL && cap.window_id == 0u) {
            if (yyjson_is_str(v)) {
                const char *ds = yyjson_get_str(v);
                if (strcasecmp(ds, "all") == 0) cap.target = FC_CAP_ALL_DISPLAYS;
                else if (strcasecmp(ds, "primary") == 0) cap.target = FC_CAP_PRIMARY_DISPLAY;
                else {
                    cap.target = FC_CAP_DISPLAY_ID;
                    cap.display_id = parse_u32_clamped(ds, 0u, 0u, UINT32_MAX);
                }
            } else if (yyjson_is_uint(v)) {
                uint32_t did = (uint32_t)yyjson_get_uint(v);
                if (did > 0u) {
                    cap.target = FC_CAP_DISPLAY_ID;
                    cap.display_id = did;
                }
            }
        }
        if ((v = yyjson_obj_get(r, "region")) && !yyjson_is_null(v)) {
            if (!parse_region_json(v, &cap.region)) {
                yyjson_doc_free(idoc);
                gui_set_error(resp, FC_GUI_ERR_INVALID, "Invalid Region Object", NULL, NULL);
                return;
            }
            cap.has_region = true;
            if (!yyjson_obj_get(r, "maxWidth")) {
                cap.max_width = 0u;
            }
        }
        if ((v = yyjson_obj_get(r, "includeScreenshot")) && yyjson_is_bool(v)) {
            include_screenshot = yyjson_get_bool(v);
        }
        if ((v = yyjson_obj_get(r, "includeAx")) && yyjson_is_bool(v)) {
            include_ax = yyjson_get_bool(v);
        }
        if ((v = yyjson_obj_get(r, "axMode")) && yyjson_is_str(v)) {
            axq.mode = parse_ax_mode(yyjson_get_str(v));
        }
        if ((v = yyjson_obj_get(r, "axFormat")) && yyjson_is_str(v)) {
            ax_compact = (strcasecmp(yyjson_get_str(v), "compact") == 0);
        }
        if ((v = yyjson_obj_get(r, "maxDepth")) && yyjson_is_uint(v)) {
            uint32_t md = (uint32_t)yyjson_get_uint(v);
            if (md >= 1u && md <= FC_GUI_MAX_AX_DEPTH) axq.max_depth = md;
        }
        if ((v = yyjson_obj_get(r, "maxNodes")) && yyjson_is_uint(v)) {
            uint32_t mn = (uint32_t)yyjson_get_uint(v);
            if (mn >= 1u && mn <= FC_GUI_MAX_AX_NODES) axq.max_nodes = mn;
        }
        if ((v = yyjson_obj_get(r, "budgetMs")) && yyjson_is_uint(v)) {
            uint32_t bm = (uint32_t)yyjson_get_uint(v);
            if (bm >= 50u && bm <= FC_GUI_MAX_AX_BUDGET_MS) axq.budget_ms = bm;
        }
        if ((v = yyjson_obj_get(r, "format")) && yyjson_is_str(v)) {
            cap.format = parse_img_format(yyjson_get_str(v));
        }
        if ((v = yyjson_obj_get(r, "quality")) && yyjson_is_uint(v)) {
            uint32_t qv = (uint32_t)yyjson_get_uint(v);
            if (qv >= 1u && qv <= 100u) cap.jpeg_quality = (uint8_t)qv;
        }
        if ((v = yyjson_obj_get(r, "maxWidth")) && yyjson_is_uint(v)) {
            uint32_t mw = (uint32_t)yyjson_get_uint(v);
            if (mw > FC_GUI_MAX_IMAGE_DIM) mw = FC_GUI_MAX_IMAGE_DIM;
            if (mw > 0u && mw < 64u) mw = 64u;
            cap.max_width = mw;
        }
        if ((v = yyjson_obj_get(r, "maxHeight")) && yyjson_is_uint(v)) {
            uint32_t mh = (uint32_t)yyjson_get_uint(v);
            if (mh > FC_GUI_MAX_IMAGE_DIM) mh = FC_GUI_MAX_IMAGE_DIM;
            if (mh > 0u && mh < 64u) mh = 64u;
            cap.max_height = mh;
        }
        if ((v = yyjson_obj_get(r, "grid")) && yyjson_is_bool(v)) ov.draw_grid = yyjson_get_bool(v);
        if ((v = yyjson_obj_get(r, "gridStep")) && yyjson_is_uint(v)) ov.grid_step = (uint32_t)yyjson_get_uint(v);
        if ((v = yyjson_obj_get(r, "gridSpace")) && yyjson_is_str(v)) {
            ov.grid_space = parse_coord_space(yyjson_get_str(v), FC_GUI_SPACE_IMAGE);
        }
        if ((v = yyjson_obj_get(r, "som")) && yyjson_is_bool(v)) ov.draw_som = yyjson_get_bool(v);
        if ((v = yyjson_obj_get(r, "cursor")) && yyjson_is_bool(v)) ov.draw_cursor = yyjson_get_bool(v);
        if ((v = yyjson_obj_get(r, "sinceHash")) && yyjson_is_str(v)) {
            (void)snprintf(since_hash, sizeof(since_hash), "%s", yyjson_get_str(v));
        }
        if ((v = yyjson_obj_get(r, "skipImageIfUnchanged")) && yyjson_is_bool(v)) {
            skip_if_unchanged = yyjson_get_bool(v);
        }
        if ((v = yyjson_obj_get(r, "dhashThreshold")) && yyjson_is_uint(v)) {
            uint32_t dt = (uint32_t)yyjson_get_uint(v);
            dhash_thresh = (dt > 64u) ? 64u : dt;
        }
        if ((v = yyjson_obj_get(r, "includeOcr")) && yyjson_is_bool(v)) {
            include_ocr = yyjson_get_bool(v);
        }
        if ((v = yyjson_obj_get(r, "ocrFallback")) && yyjson_is_bool(v)) {
            ocr_fallback = yyjson_get_bool(v);
        }
        if ((v = yyjson_obj_get(r, "ocrAccurate")) && yyjson_is_bool(v)) {
            ocr_accurate = yyjson_get_bool(v);
        }
        if ((v = yyjson_obj_get(r, "ocrLang")) && yyjson_is_str(v)) {
            (void)snprintf(ocr_lang, sizeof(ocr_lang), "%s", yyjson_get_str(v));
        }
        yyjson_doc_free(idoc);
    }

    double cur_x = 0.0, cur_y = 0.0;
    bool cur_valid = fc_gui_platform_get_cursor_host(&cur_x, &cur_y);
    ov.cursor_host_x = cur_x;
    ov.cursor_host_y = cur_y;
    ov.cursor_valid = cur_valid;

    FcGuiWindowList wins;
    memset(&wins, 0, sizeof(wins));
    (void)fc_gui_platform_list_windows(&wins);

    const FcGuiWindowInfo *active_win = NULL;
    for (uint32_t i = 0u; i < wins.count; i++) {
        if (wins.items[i].window_id == wins.active_window_id) {
            active_win = &wins.items[i];
            break;
        }
    }

    FcGuiModalList modals;
    memset(&modals, 0, sizeof(modals));
    (void)fc_gui_platform_detect_modals(axq.window_id ? axq.window_id : wins.active_window_id, &modals);

    /* Capture AX tree if requested or needed for SoM */
    FcGuiAxTree ax_tree;
    memset(&ax_tree, 0, sizeof(ax_tree));
    bool have_ax = false;
    FcGuiStatus ax_st = FC_GUI_OK;
    if (include_ax || (include_screenshot && ov.draw_som)) {
        ax_st = fc_gui_platform_ax_snapshot(&axq, &ax_tree);
        if (ax_st == FC_GUI_OK) {
            normalize_ax_tree(&ax_tree);
            have_ax = true;
            if (ax_tree.modals.count > 0u && modals.count == 0u) {
                modals = ax_tree.modals;
            }
        } else {
            fc_gui_ax_tree_free(&ax_tree);
            if (!include_screenshot) {
                gui_set_error(resp, ax_st, "Accessibility Snapshot Failed", NULL, &modals);
                return;
            }
        }
    }

    /* Capture screenshot if requested */
    FcGuiRawFrame frame;
    memset(&frame, 0, sizeof(frame));
    bool have_frame = false;
    FcGuiFrameDiff diff;
    memset(&diff, 0, sizeof(diff));
    bool omit_image = false;

    if (include_screenshot) {
        FcGuiStatus cap_st = capture_and_prepare_frame(&cap, &frame);
        if (cap_st != FC_GUI_OK) {
            if (have_ax) fc_gui_ax_tree_free(&ax_tree);
            gui_set_error(resp, cap_st, "Screenshot Capture Failed", NULL, &modals);
            return;
        }
        have_frame = true;
        engine_diff_and_update_last_frame(eng, &frame, &diff);

        if (skip_if_unchanged) {
            if (since_hash[0] != '\0') {
                if (strcasecmp(since_hash, frame.exact_hash_hex) == 0) {
                    omit_image = true;
                } else {
                    uint64_t prev_dh = 0u;
                    if (engine_find_hash_dhash(eng, since_hash, &prev_dh) &&
                        fc_gui_dhash_distance(prev_dh, frame.dhash) <= dhash_thresh) {
                        omit_image = true;
                    }
                }
            } else if (diff.compared && (!diff.changed || diff.dhash_distance <= dhash_thresh)) {
                omit_image = true;
            }
        }
    }

    /* Run native OS OCR BEFORE drawing overlays so SoM/grid labels are never OCR'd */
    FcGuiOcrResult ocr_res;
    memset(&ocr_res, 0, sizeof(ocr_res));
    bool have_ocr = false;
    bool want_ocr = should_run_ocr_fallback(have_ax ? &ax_tree : NULL, include_ocr, ocr_fallback);
    FcGuiStatus ocr_st = FC_GUI_OK;
    if (want_ocr) {
        FcGuiStatus sec_st = check_ocr_window_security(cap.window_id, &modals);
        if (sec_st != FC_GUI_OK) {
            ocr_st = sec_st;
            if (include_ocr) {
                if (have_ax) fc_gui_ax_tree_free(&ax_tree);
                fc_gui_raw_frame_free(&frame);
                gui_set_error(resp, sec_st, "OCR Blocked On Secure Or Password Application", NULL, &modals);
                return;
            }
        } else if (have_frame) {
            ocr_st = fc_gui_platform_ocr(&frame, ocr_accurate, ocr_lang[0] ? ocr_lang : NULL, &ocr_res);
            if (ocr_st == FC_GUI_OK) {
                have_ocr = true;
            } else {
                fc_gui_ocr_result_free(&ocr_res);
            }
        } else {
            FcGuiCaptureOpts ocap = cap;
            ocap.max_width = 0u;
            FcGuiRawFrame oframe;
            ocr_st = capture_and_prepare_frame(&ocap, &oframe);
            if (ocr_st == FC_GUI_OK) {
                ocr_st = fc_gui_platform_ocr(&oframe, ocr_accurate, ocr_lang[0] ? ocr_lang : NULL, &ocr_res);
                if (ocr_st == FC_GUI_OK) {
                    have_ocr = true;
                } else {
                    fc_gui_ocr_result_free(&ocr_res);
                }
                fc_gui_raw_frame_free(&oframe);
            }
        }
    }

    /* Draw overlays AFTER computing clean frame hashes/diff and OCR */
    if (have_frame && !omit_image && (ov.draw_grid || (ov.draw_som && have_ax) || ov.draw_cursor)) {
        fc_gui_image_draw_overlays(&frame, &ov, have_ax ? &ax_tree : NULL);
    }

    /* Encode image before moving AX tree into registry */
    FcGuiEncodedImage enc;
    memset(&enc, 0, sizeof(enc));
    char *b64 = NULL;
    size_t b64_len = 0u;
    if (have_frame && !omit_image) {
        FcGuiStatus est = fc_gui_platform_encode_image(frame.bgra, frame.width, frame.height,
                                                       frame.stride, cap.format, cap.jpeg_quality, &enc);
        if (est == FC_GUI_OK) {
            b64 = gui_base64_encode(enc.bytes, enc.len, &b64_len);
        }
    }

    char snap_id[FC_GUI_SNAP_ID_CAP] = "";
    (void)engine_store_snapshot(eng,
                                have_frame ? &frame.transform : NULL,
                                have_frame ? frame.exact_hash : 0u,
                                have_frame ? frame.dhash : 0u,
                                have_frame ? frame.exact_hash_hex : NULL,
                                have_frame ? frame.dhash_hex : NULL,
                                have_ax ? &ax_tree : NULL,
                                snap_id);
    if (have_ax) {
        fc_gui_ax_tree_free(&ax_tree);
    }

    FcGuiSnapshotSlot *slot = (snap_id[0] != '\0') ? engine_pin_snapshot(eng, snap_id, false, false) : NULL;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        free(b64);
        fc_gui_ocr_result_free(&ocr_res);
        fc_gui_encoded_image_free(&enc);
        fc_gui_raw_frame_free(&frame);
        engine_unpin_snapshot(eng, slot);
        gui_set_error(resp, FC_GUI_ERR_NOMEM, "Out Of Memory", NULL, NULL);
        return;
    }

    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_strcpy(doc, root, "snapshotId", snap_id);
    yyjson_mut_obj_add_str(doc, root, "platform", gui_platform_str());
    yyjson_mut_obj_add_str(doc, root, "coordSpace", fc_gui_platform_coord_space_name());

    yyjson_mut_val *cur = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_real(doc, cur, "x", cur_x);
    yyjson_mut_obj_add_real(doc, cur, "y", cur_y);
    yyjson_mut_obj_add_bool(doc, cur, "valid", cur_valid);
    yyjson_mut_obj_add_val(doc, root, "cursor", cur);

    if (active_win) {
        yyjson_mut_obj_add_val(doc, root, "activeWindow", json_window_obj(doc, active_win));
    } else {
        yyjson_mut_obj_add_null(doc, root, "activeWindow");
    }
    yyjson_mut_obj_add_val(doc, root, "modals", json_modals_arr(doc, &modals));

    if (have_frame) {
        yyjson_mut_obj_add_strcpy(doc, root, "frameHash", frame.exact_hash_hex);
        yyjson_mut_obj_add_strcpy(doc, root, "dhash", frame.dhash_hex);
        yyjson_mut_obj_add_val(doc, root, "diff", json_diff_obj(doc, &diff));
        yyjson_mut_obj_add_val(doc, root, "transform", json_transform(doc, &frame.transform));

        yyjson_mut_val *imgo = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_bool(doc, imgo, "omitted", omit_image || !b64);
        yyjson_mut_obj_add_str(doc, imgo, "mimeType",
                               enc.mime_type ? enc.mime_type
                                             : (cap.format == FC_IMG_PNG ? "image/png" : "image/jpeg"));
        yyjson_mut_obj_add_uint(doc, imgo, "width", frame.width);
        yyjson_mut_obj_add_uint(doc, imgo, "height", frame.height);
        if (b64 && !omit_image) {
            yyjson_mut_obj_add_strncpy(doc, imgo, "base64", b64, b64_len);
        }
        yyjson_mut_obj_add_val(doc, root, "image", imgo);
    }

    if (include_ax && slot && slot->has_ax) {
        append_ax_block(doc, root, &slot->ax_tree, ax_compact);
    } else if (include_ax && ax_st != FC_GUI_OK) {
        yyjson_mut_val *axerr = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, axerr, "errorCode", fc_gui_status_code_str(ax_st));
        yyjson_mut_obj_add_val(doc, root, "ax", axerr);
    }

    if (have_ocr) {
        yyjson_mut_obj_add_val(doc, root, "ocr", json_ocr_obj(doc, &ocr_res));
    } else if (want_ocr && ocr_st != FC_GUI_OK) {
        yyjson_mut_val *oerr = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, oerr, "engine", "none");
        yyjson_mut_obj_add_uint(doc, oerr, "elapsedMs", 0u);
        yyjson_mut_obj_add_uint(doc, oerr, "count", 0u);
        yyjson_mut_obj_add_val(doc, oerr, "lines", yyjson_mut_arr(doc));
        yyjson_mut_obj_add_str(doc, oerr, "errorCode", fc_gui_status_code_str(ocr_st));
        yyjson_mut_obj_add_val(doc, root, "ocr", oerr);
    }

    free(b64);
    fc_gui_ocr_result_free(&ocr_res);
    fc_gui_encoded_image_free(&enc);
    fc_gui_raw_frame_free(&frame);
    engine_unpin_snapshot(eng, slot);
    gui_set_json_resp(resp, 200, doc);
}

/* =========================================================================
 * Shared Wait And Return Execution (Used By /api/gui/act And /api/gui/wait)
 * ========================================================================= */

typedef struct GuiWaitOutcome {
    bool satisfied;
    uint32_t elapsed_ms;
    bool settled;
    double changed_pct;
    FcGuiRect diff_bbox_host;
} GuiWaitOutcome;

static void parse_wait_spec(yyjson_val *wobj, FcGuiWaitSpec *out) {
    memset(out, 0, sizeof(*out));
    if (!wobj || !yyjson_is_obj(wobj)) {
        return;
    }
    out->enabled = true;
    out->timeout_ms = 3000u;

    yyjson_val *v = NULL;
    if ((v = yyjson_obj_get(wobj, "timeoutMs")) && yyjson_is_uint(v)) {
        uint32_t t = (uint32_t)yyjson_get_uint(v);
        if (t > FC_GUI_MAX_WAIT_MS) t = FC_GUI_MAX_WAIT_MS;
        out->timeout_ms = t;
    }
    if ((v = yyjson_obj_get(wobj, "settleMs")) && yyjson_is_uint(v)) {
        uint32_t s = (uint32_t)yyjson_get_uint(v);
        if (s > FC_GUI_MAX_WAIT_MS) s = FC_GUI_MAX_WAIT_MS;
        out->settle_ms = s;
    }
    if ((v = yyjson_obj_get(wobj, "minScreenChangePct")) && yyjson_is_num(v)) {
        double p = yyjson_get_num(v);
        if (isfinite(p) && p > 0.0) out->min_screen_change_pct = p;
    }
    if ((v = yyjson_obj_get(wobj, "windowId")) && yyjson_is_uint(v)) {
        out->window_id = (uint32_t)yyjson_get_uint(v);
    }

    yyjson_val *va = yyjson_obj_get(wobj, "axAppear");
    yyjson_val *vd = yyjson_obj_get(wobj, "axDisappear");
    yyjson_val *ax_cond = NULL;
    if (va && !yyjson_is_null(va)) {
        out->wait_ax_appear = true;
        ax_cond = va;
    } else if (vd && !yyjson_is_null(vd)) {
        out->wait_ax_disappear = true;
        ax_cond = vd;
    }
    if (ax_cond) {
        if (yyjson_is_str(ax_cond)) {
            (void)snprintf(out->ax_name_contains, sizeof(out->ax_name_contains),
                           "%s", yyjson_get_str(ax_cond));
        } else if (yyjson_is_obj(ax_cond)) {
            if ((v = yyjson_obj_get(ax_cond, "role")) && yyjson_is_str(v)) {
                out->ax_role = fc_gui_role_from_str(yyjson_get_str(v));
            }
            if ((v = yyjson_obj_get(ax_cond, "nameContains")) && yyjson_is_str(v)) {
                (void)snprintf(out->ax_name_contains, sizeof(out->ax_name_contains),
                               "%s", yyjson_get_str(v));
            }
            if ((v = yyjson_obj_get(ax_cond, "identifier")) && yyjson_is_str(v)) {
                (void)snprintf(out->ax_identifier, sizeof(out->ax_identifier),
                               "%s", yyjson_get_str(v));
            }
        }
    }

    yyjson_val *voc = yyjson_obj_get(wobj, "ocrAppear");
    if (voc && !yyjson_is_null(voc)) {
        const char *os = NULL;
        if (yyjson_is_str(voc)) {
            os = yyjson_get_str(voc);
        } else if (yyjson_is_obj(voc)) {
            yyjson_val *vt = yyjson_obj_get(voc, "text");
            if (!vt) vt = yyjson_obj_get(voc, "contains");
            if (!vt) vt = yyjson_obj_get(voc, "nameContains");
            if (vt && yyjson_is_str(vt)) os = yyjson_get_str(vt);
        }
        if (os && os[0] != '\0') {
            out->wait_ocr_appear = true;
            (void)snprintf(out->ocr_appear, sizeof(out->ocr_appear), "%s", os);
        }
    }
}

static void parse_return_spec(yyjson_val *robj, FcGuiReturnSpec *out) {
    memset(out, 0, sizeof(*out));
    init_default_ax_query(&out->ax_query);
    init_default_capture_opts(&out->cap_opts);
    out->overlay_opts.grid_space = FC_GUI_SPACE_IMAGE;
    out->ax_compact_text = true;

    if (!robj || !yyjson_is_obj(robj)) {
        return;
    }
    yyjson_val *v = NULL;
    if ((v = yyjson_obj_get(robj, "ax")) && yyjson_is_bool(v)) {
        out->return_ax = yyjson_get_bool(v);
    }
    if ((v = yyjson_obj_get(robj, "screenshot")) && yyjson_is_bool(v)) {
        out->return_screenshot = yyjson_get_bool(v);
    }
    if ((v = yyjson_obj_get(robj, "axFormat")) && yyjson_is_str(v)) {
        out->ax_compact_text = (strcasecmp(yyjson_get_str(v), "compact") == 0);
    }
    if ((v = yyjson_obj_get(robj, "axMode")) && yyjson_is_str(v)) {
        out->ax_query.mode = parse_ax_mode(yyjson_get_str(v));
    }
    if ((v = yyjson_obj_get(robj, "maxDepth")) && yyjson_is_uint(v)) {
        uint32_t md = (uint32_t)yyjson_get_uint(v);
        if (md >= 1u && md <= FC_GUI_MAX_AX_DEPTH) out->ax_query.max_depth = md;
    }
    if ((v = yyjson_obj_get(robj, "maxNodes")) && yyjson_is_uint(v)) {
        uint32_t mn = (uint32_t)yyjson_get_uint(v);
        if (mn >= 1u && mn <= FC_GUI_MAX_AX_NODES) out->ax_query.max_nodes = mn;
    }
    if ((v = yyjson_obj_get(robj, "windowId")) && yyjson_is_uint(v)) {
        uint32_t wid = (uint32_t)yyjson_get_uint(v);
        if (wid > 0u) {
            out->ax_query.window_id = wid;
            out->cap_opts.target = FC_CAP_WINDOW;
            out->cap_opts.window_id = wid;
        }
    }
    if ((v = yyjson_obj_get(robj, "som")) && yyjson_is_bool(v)) out->overlay_opts.draw_som = yyjson_get_bool(v);
    if ((v = yyjson_obj_get(robj, "grid")) && yyjson_is_bool(v)) out->overlay_opts.draw_grid = yyjson_get_bool(v);
    if ((v = yyjson_obj_get(robj, "cursor")) && yyjson_is_bool(v)) out->overlay_opts.draw_cursor = yyjson_get_bool(v);
    if ((v = yyjson_obj_get(robj, "maxWidth")) && yyjson_is_uint(v)) {
        uint32_t mw = (uint32_t)yyjson_get_uint(v);
        if (mw > FC_GUI_MAX_IMAGE_DIM) mw = FC_GUI_MAX_IMAGE_DIM;
        if (mw > 0u && mw < 64u) mw = 64u;
        out->cap_opts.max_width = mw;
    }
    if ((v = yyjson_obj_get(robj, "format")) && yyjson_is_str(v)) {
        out->cap_opts.format = parse_img_format(yyjson_get_str(v));
    }
    if ((v = yyjson_obj_get(robj, "quality")) && yyjson_is_uint(v)) {
        uint32_t qv = (uint32_t)yyjson_get_uint(v);
        if (qv >= 1u && qv <= 100u) out->cap_opts.jpeg_quality = (uint8_t)qv;
    }
}

static bool ax_tree_matches_wait(const FcGuiAxTree *tree, const FcGuiWaitSpec *spec) {
    if (!tree || !tree->nodes) return false;
    for (uint32_t i = 0u; i < tree->count; i++) {
        const FcGuiAxNode *n = &tree->nodes[i];
        if (spec->ax_role != FC_ROLE_UNKNOWN && n->role != spec->ax_role) continue;
        if (spec->ax_identifier[0] != '\0' && strcmp(n->identifier, spec->ax_identifier) != 0) continue;
        if (spec->ax_name_contains[0] != '\0' &&
            !str_contains_ci_gui(n->name, spec->ax_name_contains) &&
            !str_contains_ci_gui(n->value, spec->ax_name_contains)) {
            continue;
        }
        return true;
    }
    return false;
}

static void execute_wait_loop(Hub *hub,
                              const FcGuiWaitSpec *spec,
                              const FcGuiRawFrame *opt_baseline,
                              GuiWaitOutcome *out) {
    memset(out, 0, sizeof(*out));
    if (!spec || !spec->enabled) {
        out->satisfied = true;
        return;
    }

    uint64_t start_ms = monotonic_ms();
    uint32_t timeout = (spec->timeout_ms > 0u) ? spec->timeout_ms : 3000u;
    if (timeout > FC_GUI_MAX_WAIT_MS) timeout = FC_GUI_MAX_WAIT_MS;
    uint64_t deadline_ms = start_ms + timeout;

    FcGuiCaptureOpts cap;
    init_default_capture_opts(&cap);
    cap.max_width = 720u; /* Fast low-res poll for settle/change checks */
    if (spec->window_id > 0u) {
        cap.target = FC_CAP_WINDOW;
        cap.window_id = spec->window_id;
    }

    FcGuiRawFrame local_baseline;
    memset(&local_baseline, 0, sizeof(local_baseline));
    const FcGuiRawFrame *base_ptr = opt_baseline;
    if (!base_ptr && (spec->min_screen_change_pct > 0.0 || spec->settle_ms > 0u)) {
        if (capture_and_prepare_frame(&cap, &local_baseline) == FC_GUI_OK) {
            base_ptr = &local_baseline;
        }
    }

    uint64_t last_hash = base_ptr ? base_ptr->exact_hash : 0u;
    uint64_t quiet_since_ms = start_ms;
    bool change_met = (spec->min_screen_change_pct <= 0.0);
    bool ax_met = (!spec->wait_ax_appear && !spec->wait_ax_disappear);
    bool ocr_met = !spec->wait_ocr_appear;
    bool settle_met = (spec->settle_ms == 0u);
    bool first_iter = true;

    for (;;) {
        if (hub && hub_stopping(hub)) {
            break;
        }

        uint64_t now_ms = monotonic_ms();
        cap.wake_display = first_iter;

        /* 1. Screen change / settle check */
        if (spec->min_screen_change_pct > 0.0 || spec->settle_ms > 0u) {
            FcGuiRawFrame poll_frame;
            if (capture_and_prepare_frame(&cap, &poll_frame) == FC_GUI_OK) {
                if (base_ptr) {
                    FcGuiFrameDiff d;
                    fc_gui_image_diff(base_ptr, &poll_frame, &d);
                    if (d.compared) {
                        out->changed_pct = d.changed_pct;
                        out->diff_bbox_host = d.diff_bbox_host;
                        if (d.changed_pct >= spec->min_screen_change_pct) {
                            change_met = true;
                        }
                    }
                }
                if (spec->settle_ms > 0u) {
                    if (last_hash != 0u && poll_frame.exact_hash == last_hash) {
                        if (now_ms >= quiet_since_ms && (now_ms - quiet_since_ms) >= spec->settle_ms) {
                            settle_met = true;
                            out->settled = true;
                        }
                    } else {
                        last_hash = poll_frame.exact_hash;
                        quiet_since_ms = now_ms;
                        settle_met = false;
                        out->settled = false;
                    }
                }
                fc_gui_raw_frame_free(&poll_frame);
            }
        }

        /* 2. AX appear / disappear check */
        if (spec->wait_ax_appear || spec->wait_ax_disappear) {
            FcGuiAxQuery axq;
            init_default_ax_query(&axq);
            axq.window_id = spec->window_id;
            axq.mode = FC_AX_MODE_COMPACT;
            axq.budget_ms = 250u;
            FcGuiAxTree tree;
            memset(&tree, 0, sizeof(tree));
            if (fc_gui_platform_ax_snapshot(&axq, &tree) == FC_GUI_OK) {
                normalize_ax_tree(&tree);
                bool present = ax_tree_matches_wait(&tree, spec);
                ax_met = spec->wait_ax_appear ? present : !present;
            }
            fc_gui_ax_tree_free(&tree);
        }

        /* 3. Native OS OCR appear check */
        if (spec->wait_ocr_appear && !ocr_met) {
            if (check_ocr_window_security(spec->window_id, NULL) == FC_GUI_OK) {
                FcGuiCaptureOpts ocap = cap;
                ocap.max_width = 0u;
                ocap.wake_display = first_iter;
                FcGuiRawFrame oframe;
                if (capture_and_prepare_frame(&ocap, &oframe) == FC_GUI_OK) {
                    FcGuiOcrResult ores;
                    memset(&ores, 0, sizeof(ores));
                    if (fc_gui_platform_ocr(&oframe, false, NULL, &ores) == FC_GUI_OK) {
                        if (match_ocr_result_by_text(&ores, spec->ocr_appear, NULL, NULL)) {
                            ocr_met = true;
                        }
                    }
                    fc_gui_ocr_result_free(&ores);
                    fc_gui_raw_frame_free(&oframe);
                }
            }
        }

        first_iter = false;

        if (change_met && ax_met && ocr_met && settle_met) {
            out->satisfied = true;
            break;
        }

        now_ms = monotonic_ms();
        if (now_ms >= deadline_ms) {
            break;
        }
        uint64_t rem = deadline_ms - now_ms;
        gui_sleep_ms((rem < 60u) ? (uint32_t)rem : 60u);
    }

    fc_gui_raw_frame_free(&local_baseline);
    uint64_t end_ms = monotonic_ms();
    out->elapsed_ms = (end_ms >= start_ms) ? (uint32_t)(end_ms - start_ms) : 0u;
}

static void append_return_block(FcGuiEngine *eng,
                                yyjson_mut_doc *doc,
                                yyjson_mut_val *root,
                                const FcGuiReturnSpec *ret) {
    if (!eng || !ret || (!ret->return_ax && !ret->return_screenshot)) {
        return;
    }

    FcGuiAxTree ax_tree;
    memset(&ax_tree, 0, sizeof(ax_tree));
    bool have_ax = false;
    if (ret->return_ax || (ret->return_screenshot && ret->overlay_opts.draw_som)) {
        if (fc_gui_platform_ax_snapshot(&ret->ax_query, &ax_tree) == FC_GUI_OK) {
            normalize_ax_tree(&ax_tree);
            have_ax = true;
        } else {
            fc_gui_ax_tree_free(&ax_tree);
        }
    }

    FcGuiRawFrame frame;
    memset(&frame, 0, sizeof(frame));
    bool have_frame = false;
    FcGuiEncodedImage enc;
    memset(&enc, 0, sizeof(enc));
    char *b64 = NULL;
    size_t b64_len = 0u;

    if (ret->return_screenshot) {
        if (capture_and_prepare_frame(&ret->cap_opts, &frame) == FC_GUI_OK) {
            have_frame = true;
            FcGuiFrameDiff dummy_diff;
            engine_diff_and_update_last_frame(eng, &frame, &dummy_diff);

            FcGuiOverlayOpts ov = ret->overlay_opts;
            if (ov.draw_cursor) {
                ov.cursor_valid = fc_gui_platform_get_cursor_host(&ov.cursor_host_x, &ov.cursor_host_y);
            }
            if (ov.draw_grid || (ov.draw_som && have_ax) || ov.draw_cursor) {
                fc_gui_image_draw_overlays(&frame, &ov, have_ax ? &ax_tree : NULL);
            }
            if (fc_gui_platform_encode_image(frame.bgra, frame.width, frame.height, frame.stride,
                                             ret->cap_opts.format, ret->cap_opts.jpeg_quality, &enc) == FC_GUI_OK) {
                b64 = gui_base64_encode(enc.bytes, enc.len, &b64_len);
            }
        }
    }

    char snap_id[FC_GUI_SNAP_ID_CAP] = "";
    (void)engine_store_snapshot(eng,
                                have_frame ? &frame.transform : NULL,
                                have_frame ? frame.exact_hash : 0u,
                                have_frame ? frame.dhash : 0u,
                                have_frame ? frame.exact_hash_hex : NULL,
                                have_frame ? frame.dhash_hex : NULL,
                                have_ax ? &ax_tree : NULL,
                                snap_id);
    if (have_ax) {
        fc_gui_ax_tree_free(&ax_tree);
    }

    FcGuiSnapshotSlot *slot = (snap_id[0] != '\0') ? engine_pin_snapshot(eng, snap_id, false, false) : NULL;
    if (snap_id[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, root, "snapshotId", snap_id);
    }
    if (have_frame) {
        yyjson_mut_obj_add_val(doc, root, "transform", json_transform(doc, &frame.transform));
        yyjson_mut_val *imgo = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_bool(doc, imgo, "omitted", b64 == NULL);
        yyjson_mut_obj_add_str(doc, imgo, "mimeType",
                               enc.mime_type ? enc.mime_type
                                             : (ret->cap_opts.format == FC_IMG_PNG ? "image/png" : "image/jpeg"));
        yyjson_mut_obj_add_uint(doc, imgo, "width", frame.width);
        yyjson_mut_obj_add_uint(doc, imgo, "height", frame.height);
        if (b64) {
            yyjson_mut_obj_add_strncpy(doc, imgo, "base64", b64, b64_len);
        }
        yyjson_mut_obj_add_val(doc, root, "image", imgo);
    }
    if (ret->return_ax && slot && slot->has_ax) {
        append_ax_block(doc, root, &slot->ax_tree, ret->ax_compact_text);
    }

    free(b64);
    fc_gui_encoded_image_free(&enc);
    fc_gui_raw_frame_free(&frame);
    engine_unpin_snapshot(eng, slot);
}

/* =========================================================================
 * Endpoint 8: POST /api/gui/act (Compound Act + Wait + Verify)
 * ========================================================================= */

static FcGuiActionKind parse_action_kind(const char *s) {
    if (!s) return FC_GUI_ACT_NONE;
    if (strcasecmp(s, "click") == 0)         return FC_GUI_ACT_CLICK;
    if (strcasecmp(s, "double_click") == 0)  return FC_GUI_ACT_DOUBLE_CLICK;
    if (strcasecmp(s, "right_click") == 0)   return FC_GUI_ACT_RIGHT_CLICK;
    if (strcasecmp(s, "hover") == 0 || strcasecmp(s, "move") == 0) return FC_GUI_ACT_HOVER;
    if (strcasecmp(s, "mouse_down") == 0)    return FC_GUI_ACT_MOUSE_DOWN;
    if (strcasecmp(s, "mouse_up") == 0)      return FC_GUI_ACT_MOUSE_UP;
    if (strcasecmp(s, "drag") == 0)          return FC_GUI_ACT_DRAG;
    if (strcasecmp(s, "scroll") == 0)        return FC_GUI_ACT_SCROLL;
    if (strcasecmp(s, "type") == 0)          return FC_GUI_ACT_TYPE;
    if (strcasecmp(s, "set_value") == 0)     return FC_GUI_ACT_SET_VALUE;
    if (strcasecmp(s, "key") == 0)           return FC_GUI_ACT_KEY;
    if (strcasecmp(s, "focus_window") == 0 || strcasecmp(s, "focus") == 0) return FC_GUI_ACT_FOCUS_WINDOW;
    if (strcasecmp(s, "ax_action") == 0)     return FC_GUI_ACT_AX_ACTION;
    if (strcasecmp(s, "clipboard_get") == 0) return FC_GUI_ACT_CLIPBOARD_GET;
    if (strcasecmp(s, "clipboard_set") == 0) return FC_GUI_ACT_CLIPBOARD_SET;
    if (strcasecmp(s, "sleep") == 0)         return FC_GUI_ACT_SLEEP;
    return FC_GUI_ACT_NONE;
}

static uint8_t parse_modifiers_val(yyjson_val *v) {
    uint8_t mods = 0u;
    if (!v) return 0u;
    if (yyjson_is_arr(v)) {
        size_t i = 0u, max = 0u;
        yyjson_val *el = NULL;
        yyjson_arr_foreach(v, i, max, el) {
            if (!yyjson_is_str(el)) continue;
            const char *s = yyjson_get_str(el);
            if (strcasecmp(s, "primary") == 0) mods |= FC_MOD_PRIMARY;
            else if (strcasecmp(s, "cmd") == 0 || strcasecmp(s, "command") == 0 || strcasecmp(s, "meta") == 0) mods |= MD_MOD_CMD;
            else if (strcasecmp(s, "ctrl") == 0 || strcasecmp(s, "control") == 0) mods |= MD_MOD_CTRL;
            else if (strcasecmp(s, "alt") == 0 || strcasecmp(s, "opt") == 0 || strcasecmp(s, "option") == 0) mods |= MD_MOD_OPT;
            else if (strcasecmp(s, "shift") == 0) mods |= MD_MOD_SHIFT;
            else if (strcasecmp(s, "fn") == 0) mods |= MD_MOD_FN;
        }
    }
    return mods;
}

static bool parse_action_step(yyjson_val *obj, FcGuiActionStep *step) {
    memset(step, 0, sizeof(*step));
    if (!obj || !yyjson_is_obj(obj)) return false;

    yyjson_val *va = yyjson_obj_get(obj, "action");
    if (!va || !yyjson_is_str(va)) return false;
    step->kind = parse_action_kind(yyjson_get_str(va));
    if (step->kind == FC_GUI_ACT_NONE) return false;

    step->button = MD_BTN_LEFT;
    step->click_count = 1u;
    step->space = FC_GUI_SPACE_HOST;
    step->mode = FC_INPUT_AUTO;
    step->text_method = FC_TEXT_AUTO;
    step->rebind = true;

    if (step->kind == FC_GUI_ACT_DOUBLE_CLICK) step->click_count = 2u;
    if (step->kind == FC_GUI_ACT_RIGHT_CLICK) step->button = MD_BTN_RIGHT;

    yyjson_val *v = NULL;
    if ((v = yyjson_obj_get(obj, "snapshotId")) && yyjson_is_str(v)) {
        (void)snprintf(step->snapshot_id, sizeof(step->snapshot_id), "%s", yyjson_get_str(v));
    }
    if ((v = yyjson_obj_get(obj, "ref")) && yyjson_is_str(v)) {
        (void)snprintf(step->ref, sizeof(step->ref), "%s", yyjson_get_str(v));
    }
    if ((v = yyjson_obj_get(obj, "windowId")) && yyjson_is_uint(v)) {
        step->window_id = (uint32_t)yyjson_get_uint(v);
    }
    if ((v = yyjson_obj_get(obj, "appName")) && yyjson_is_str(v)) {
        (void)snprintf(step->app_name, sizeof(step->app_name), "%s", yyjson_get_str(v));
    } else if ((v = yyjson_obj_get(obj, "app")) && yyjson_is_str(v)) {
        (void)snprintf(step->app_name, sizeof(step->app_name), "%s", yyjson_get_str(v));
    }

    yyjson_val *vx = yyjson_obj_get(obj, "x");
    yyjson_val *vy = yyjson_obj_get(obj, "y");
    if (vx && vy && yyjson_is_num(vx) && yyjson_is_num(vy)) {
        step->has_point = true;
        step->x = yyjson_get_num(vx);
        step->y = yyjson_get_num(vy);
    }
    yyjson_val *vtx = yyjson_obj_get(obj, "toX");
    yyjson_val *vty = yyjson_obj_get(obj, "toY");
    if (vtx && vty && yyjson_is_num(vtx) && yyjson_is_num(vty)) {
        step->to_x = yyjson_get_num(vtx);
        step->to_y = yyjson_get_num(vty);
    }
    /* Support {from: {x, y}, to: {x, y}} drag shorthand */
    yyjson_val *vfrom = yyjson_obj_get(obj, "from");
    yyjson_val *vto = yyjson_obj_get(obj, "to");
    if (vfrom && yyjson_is_obj(vfrom)) {
        yyjson_val *fx = yyjson_obj_get(vfrom, "x");
        yyjson_val *fy = yyjson_obj_get(vfrom, "y");
        if (fx && fy && yyjson_is_num(fx) && yyjson_is_num(fy)) {
            step->has_point = true;
            step->x = yyjson_get_num(fx);
            step->y = yyjson_get_num(fy);
        }
    }
    if (vto && yyjson_is_obj(vto)) {
        yyjson_val *tx = yyjson_obj_get(vto, "x");
        yyjson_val *ty = yyjson_obj_get(vto, "y");
        if (tx && ty && yyjson_is_num(tx) && yyjson_is_num(ty)) {
            step->to_x = yyjson_get_num(tx);
            step->to_y = yyjson_get_num(ty);
        }
    }

    if ((v = yyjson_obj_get(obj, "space")) && yyjson_is_str(v)) {
        step->space = parse_coord_space(yyjson_get_str(v), FC_GUI_SPACE_HOST);
    }
    if ((v = yyjson_obj_get(obj, "button")) && yyjson_is_str(v)) {
        const char *bs = yyjson_get_str(v);
        if (strcasecmp(bs, "right") == 0) step->button = MD_BTN_RIGHT;
        else if (strcasecmp(bs, "middle") == 0) step->button = MD_BTN_MIDDLE;
        else step->button = MD_BTN_LEFT;
    }
    if ((v = yyjson_obj_get(obj, "clickCount")) && yyjson_is_uint(v)) {
        uint32_t cc = (uint32_t)yyjson_get_uint(v);
        if (cc >= 1u && cc <= 3u) step->click_count = (uint8_t)cc;
    } else if ((v = yyjson_obj_get(obj, "count")) && yyjson_is_uint(v)) {
        uint32_t cc = (uint32_t)yyjson_get_uint(v);
        if (cc >= 1u && cc <= 3u) step->click_count = (uint8_t)cc;
    }
    step->modifiers = parse_modifiers_val(yyjson_obj_get(obj, "modifiers"));
    if ((v = yyjson_obj_get(obj, "dx")) && yyjson_is_num(v)) step->dx = (int32_t)llround(yyjson_get_num(v));
    if ((v = yyjson_obj_get(obj, "dy")) && yyjson_is_num(v)) step->dy = (int32_t)llround(yyjson_get_num(v));
    if ((v = yyjson_obj_get(obj, "durationMs")) && yyjson_is_uint(v)) {
        uint32_t dm = (uint32_t)yyjson_get_uint(v);
        step->duration_ms = (dm > FC_GUI_MAX_WAIT_MS) ? FC_GUI_MAX_WAIT_MS : dm;
    } else if ((v = yyjson_obj_get(obj, "ms")) && yyjson_is_uint(v)) {
        uint32_t dm = (uint32_t)yyjson_get_uint(v);
        step->duration_ms = (dm > FC_GUI_MAX_WAIT_MS) ? FC_GUI_MAX_WAIT_MS : dm;
    }
    if ((v = yyjson_obj_get(obj, "mode")) && yyjson_is_str(v)) {
        const char *ms = yyjson_get_str(v);
        if (strcasecmp(ms, "ax") == 0) step->mode = FC_INPUT_AX;
        else if (strcasecmp(ms, "hardware") == 0) step->mode = FC_INPUT_HARDWARE;
        else step->mode = FC_INPUT_AUTO;
    }
    if ((v = yyjson_obj_get(obj, "method")) && yyjson_is_str(v)) {
        const char *tm = yyjson_get_str(v);
        if (strcasecmp(tm, "paste") == 0) step->text_method = FC_TEXT_PASTE;
        else if (strcasecmp(tm, "keystrokes") == 0) step->text_method = FC_TEXT_KEYSTROKES;
        else if (strcasecmp(tm, "ax_value") == 0) step->text_method = FC_TEXT_AX_VALUE;
        else step->text_method = FC_TEXT_AUTO;
    }
    if ((v = yyjson_obj_get(obj, "axAction")) && yyjson_is_str(v)) {
        (void)snprintf(step->ax_action, sizeof(step->ax_action), "%s", yyjson_get_str(v));
    }
    if ((v = yyjson_obj_get(obj, "combo")) && yyjson_is_str(v)) {
        (void)snprintf(step->key_combo, sizeof(step->key_combo), "%s", yyjson_get_str(v));
    } else if ((v = yyjson_obj_get(obj, "key")) && yyjson_is_str(v)) {
        (void)snprintf(step->key_combo, sizeof(step->key_combo), "%s", yyjson_get_str(v));
    }
    yyjson_val *vt = yyjson_obj_get(obj, "text");
    if (!vt) vt = yyjson_obj_get(obj, "value");
    if (vt && yyjson_is_str(vt)) {
        const char *ts = yyjson_get_str(vt);
        size_t tlen = yyjson_get_len(vt);
        if (tlen > FC_GUI_MAX_BODY_BYTES) return false;
        step->text = (char *)malloc(tlen + 1u);
        if (!step->text) return false;
        if (tlen > 0u) memcpy(step->text, ts, tlen);
        step->text[tlen] = '\0';
        step->text_len = tlen;
    }
    if ((v = yyjson_obj_get(obj, "clearFirst")) && yyjson_is_bool(v)) step->clear_first = yyjson_get_bool(v);
    if ((v = yyjson_obj_get(obj, "submit")) && yyjson_is_bool(v)) step->submit = yyjson_get_bool(v);
    if ((v = yyjson_obj_get(obj, "sensitive")) && yyjson_is_bool(v)) step->sensitive = yyjson_get_bool(v);
    if ((v = yyjson_obj_get(obj, "allowMoved")) && yyjson_is_bool(v)) step->allow_moved = yyjson_get_bool(v);
    if ((v = yyjson_obj_get(obj, "rebind")) && yyjson_is_bool(v)) step->rebind = yyjson_get_bool(v);
    return true;
}

static bool point_in_rect(double x, double y, const FcGuiRect *r) {
    return r->w > 0.0 && r->h > 0.0 &&
           x >= r->x && x <= (r->x + r->w) &&
           y >= r->y && y <= (r->y + r->h);
}

static bool is_modal_targeted(const FcGuiModalList *modals, uint32_t target_wid, bool has_pt, double hx, double hy) {
    for (uint32_t i = 0u; i < modals->count; i++) {
        const FcGuiModalInfo *m = &modals->items[i];
        if (target_wid != 0u && m->window_id != 0u &&
            m->window_id == target_wid && m->window_id != m->parent_window_id) {
            return true;
        }
        if (has_pt && point_in_rect(hx, hy, &m->bounds)) {
            return true;
        }
    }
    return false;
}

bool fc_gui_test_is_modal_targeted(const FcGuiModalList *modals,
                                   uint32_t target_wid,
                                   bool has_pt,
                                   double hx,
                                   double hy) {
    return is_modal_targeted(modals, target_wid, has_pt, hx, hy);
}

/* Unique semantic rebind when a live platform_ref goes stale. */
static bool try_semantic_rebind(const FcGuiAxTree *old_tree,
                                const FcGuiAxNode *old_node,
                                FcGuiAxTree *out_fresh_tree,
                                uint32_t *out_matched_idx) {
    memset(out_fresh_tree, 0, sizeof(*out_fresh_tree));
    FcGuiAxQuery q;
    init_default_ax_query(&q);
    q.window_id = old_tree->window_id;
    q.pid = old_tree->pid;
    q.mode = FC_AX_MODE_FULL;
    q.max_nodes = FC_GUI_MAX_AX_NODES;
    if (fc_gui_platform_ax_snapshot(&q, out_fresh_tree) != FC_GUI_OK) {
        fc_gui_ax_tree_free(out_fresh_tree);
        return false;
    }
    normalize_ax_tree(out_fresh_tree);

    const char *old_parent_name = NULL;
    FcGuiRole old_parent_role = FC_ROLE_UNKNOWN;
    if (old_node->parent_idx >= 0 && (uint32_t)old_node->parent_idx < old_tree->count) {
        old_parent_name = old_tree->nodes[old_node->parent_idx].name;
        old_parent_role = old_tree->nodes[old_node->parent_idx].role;
    }

    uint32_t matches = 0u;
    uint32_t matched_idx = 0u;

    for (uint32_t i = 0u; i < out_fresh_tree->count; i++) {
        const FcGuiAxNode *cand = &out_fresh_tree->nodes[i];
        if (cand->role != old_node->role) continue;

        bool id_match = (old_node->identifier[0] != '\0' &&
                         strcmp(cand->identifier, old_node->identifier) == 0);
        bool name_match = (old_node->name[0] != '\0' &&
                           strcmp(cand->name, old_node->name) == 0);

        if (old_node->identifier[0] != '\0') {
            if (!id_match) continue;
        } else if (old_node->name[0] != '\0') {
            if (!name_match) continue;
            if (old_parent_role != FC_ROLE_UNKNOWN && cand->parent_idx >= 0 &&
                (uint32_t)cand->parent_idx < out_fresh_tree->count) {
                const FcGuiAxNode *cp = &out_fresh_tree->nodes[cand->parent_idx];
                if (cp->role != old_parent_role) continue;
                if (old_parent_name && old_parent_name[0] && strcmp(cp->name, old_parent_name) != 0) continue;
            }
        } else {
            continue;
        }

        matches++;
        matched_idx = i;
        if (matches > 1u) {
            break; /* Fail closed on ambiguous match */
        }
    }

    if (matches == 1u) {
        *out_matched_idx = matched_idx;
        return true;
    }
    fc_gui_ax_tree_free(out_fresh_tree);
    return false;
}

static FcGuiStatus try_lock_act_mutex(FcGuiEngine *eng, Hub *hub) {
    uint64_t deadline = monotonic_ms() + 2000u;
    for (;;) {
        if (pthread_mutex_trylock(&eng->act_mu) == 0) {
            return FC_GUI_OK;
        }
        if ((hub && hub_stopping(hub)) || monotonic_ms() >= deadline) {
            return FC_GUI_ERR_BUSY;
        }
        gui_sleep_ms(15u);
    }
}

static FcGuiStatus ensure_step_focus(FcGuiFocusPolicy policy,
                                     uint32_t target_wid,
                                     uint32_t *active_wid_io,
                                     bool *focus_changed_io) {
    if (target_wid == 0u || target_wid == *active_wid_io) {
        return FC_GUI_OK;
    }
    if (policy == FC_FOCUS_REQUIRE) {
        return FC_GUI_ERR_NOT_ACTIONABLE;
    }
    FcGuiStatus fst = fc_gui_platform_focus_window(target_wid, true);
    if (fst == FC_GUI_OK) {
        *active_wid_io = target_wid;
        *focus_changed_io = true;
        gui_sleep_ms(40u);
    }
    return fst;
}

static FcGuiStatus perform_hw_click(double hx, double hy, uint8_t button, uint8_t click_count, uint8_t mods) {
    FcGuiStatus st = fc_gui_platform_mouse_move(hx, hy);
    if (st != FC_GUI_OK) return st;
    if (click_count < 1u) click_count = 1u;
    for (uint8_t c = 1u; c <= click_count; c++) {
        st = fc_gui_platform_mouse_button(hx, hy, button, true, c, mods);
        if (st != FC_GUI_OK) return st;
        st = fc_gui_platform_mouse_button(hx, hy, button, false, c, mods);
        if (st != FC_GUI_OK) return st;
    }
    return FC_GUI_OK;
}

void handle_gui_act_post(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (!hub || !req || !resp) return;
    FcGuiEngine *eng = hub_gui(hub);
    if (!eng) {
        gui_set_error(resp, FC_GUI_ERR_UNSUPPORTED, "GUI Engine Unavailable", NULL, NULL);
        return;
    }
    if (!req->body || req->body_len == 0u || req->body_len > FC_GUI_MAX_BODY_BYTES) {
        gui_set_error(resp, FC_GUI_ERR_INVALID, "Invalid Or Missing JSON Request Body", NULL, NULL);
        return;
    }

    yyjson_doc *idoc = yyjson_read((const char *)req->body, req->body_len, 0);
    if (!idoc) {
        gui_set_error(resp, FC_GUI_ERR_INVALID, "Invalid JSON", NULL, NULL);
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(idoc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(idoc);
        gui_set_error(resp, FC_GUI_ERR_INVALID, "Expected JSON Object", NULL, NULL);
        return;
    }

    FcGuiFocusPolicy focus_policy = FC_FOCUS_AUTO;
    yyjson_val *vfp = yyjson_obj_get(root, "focusPolicy");
    if (vfp && yyjson_is_str(vfp)) {
        const char *fps = yyjson_get_str(vfp);
        if (strcasecmp(fps, "preserve") == 0) focus_policy = FC_FOCUS_PRESERVE;
        else if (strcasecmp(fps, "require") == 0) focus_policy = FC_FOCUS_REQUIRE;
    }
    bool ignore_modal = false;
    yyjson_val *vim = yyjson_obj_get(root, "ignoreModal");
    if (vim && yyjson_is_bool(vim)) ignore_modal = yyjson_get_bool(vim);

    char top_snap[FC_GUI_SNAP_ID_CAP] = "";
    yyjson_val *vts = yyjson_obj_get(root, "snapshotId");
    if (vts && yyjson_is_str(vts)) {
        (void)snprintf(top_snap, sizeof(top_snap), "%s", yyjson_get_str(vts));
    }
    uint32_t top_wid = 0u;
    yyjson_val *vtw = yyjson_obj_get(root, "windowId");
    if (vtw && yyjson_is_uint(vtw)) {
        top_wid = (uint32_t)yyjson_get_uint(vtw);
    }

    FcGuiActionStep steps[FC_GUI_MAX_BATCH_STEPS];
    memset(steps, 0, sizeof(steps));
    size_t step_count = 0u;
    bool parse_ok = true;

    yyjson_val *vsteps = yyjson_obj_get(root, "steps");
    if (vsteps && yyjson_is_arr(vsteps)) {
        size_t n = yyjson_arr_size(vsteps);
        if (n == 0u || n > FC_GUI_MAX_BATCH_STEPS) {
            parse_ok = false;
        } else {
            size_t idx = 0u, max = 0u;
            yyjson_val *item = NULL;
            yyjson_arr_foreach(vsteps, idx, max, item) {
                if (!parse_action_step(item, &steps[step_count])) {
                    parse_ok = false;
                    break;
                }
                if (steps[step_count].snapshot_id[0] == '\0' && top_snap[0] != '\0') {
                    (void)snprintf(steps[step_count].snapshot_id, sizeof(steps[step_count].snapshot_id),
                                   "%s", top_snap);
                }
                if (steps[step_count].window_id == 0u && top_wid != 0u) {
                    steps[step_count].window_id = top_wid;
                }
                step_count++;
            }
        }
    } else if (yyjson_obj_get(root, "action") != NULL) {
        /* Top-level single-action shorthand */
        if (parse_action_step(root, &steps[0])) {
            step_count = 1u;
        } else {
            parse_ok = false;
        }
    } else {
        parse_ok = false;
    }

    FcGuiWaitSpec wait_spec;
    parse_wait_spec(yyjson_obj_get(root, "wait"), &wait_spec);
    if (wait_spec.enabled && wait_spec.window_id == 0u && top_wid != 0u) {
        wait_spec.window_id = top_wid;
    }
    FcGuiReturnSpec ret_spec;
    parse_return_spec(yyjson_obj_get(root, "return"), &ret_spec);
    if (top_wid != 0u) {
        if (ret_spec.ax_query.window_id == 0u) ret_spec.ax_query.window_id = top_wid;
        if (ret_spec.cap_opts.window_id == 0u) {
            ret_spec.cap_opts.target = FC_CAP_WINDOW;
            ret_spec.cap_opts.window_id = top_wid;
        }
    }

    yyjson_doc_free(idoc);

    if (!parse_ok || step_count == 0u) {
        for (size_t i = 0u; i < step_count; i++) free(steps[i].text);
        gui_set_error(resp, FC_GUI_ERR_INVALID, "Invalid Action Or Steps Specification", NULL, NULL);
        return;
    }

    /* Validate snapshot refs before checking platform availability so expired snapshots still return 409 cleanly */
    if (!fc_gui_platform_available()) {
        for (size_t i = 0u; i < step_count; i++) {
            if (steps[i].snapshot_id[0] != '\0') {
                FcGuiSnapshotSlot *chk = engine_pin_snapshot(eng, steps[i].snapshot_id, false, false);
                if (!chk) {
                    char bad_snap[FC_GUI_SNAP_ID_CAP];
                    (void)snprintf(bad_snap, sizeof(bad_snap), "%s", steps[i].snapshot_id);
                    for (size_t k = 0u; k < step_count; k++) free(steps[k].text);
                    gui_set_error(resp, FC_GUI_ERR_SNAPSHOT_EXPIRED,
                                  "Snapshot Expired Or Evicted", bad_snap, NULL);
                    return;
                }
                engine_unpin_snapshot(eng, chk);
            }
        }
        for (size_t i = 0u; i < step_count; i++) free(steps[i].text);
        gui_set_error(resp, FC_GUI_ERR_UNSUPPORTED, "GUI Automation Unavailable On This Host", NULL, NULL);
        return;
    }

    FcGuiStatus lock_st = try_lock_act_mutex(eng, hub);
    if (lock_st != FC_GUI_OK) {
        for (size_t i = 0u; i < step_count; i++) free(steps[i].text);
        gui_set_error(resp, lock_st, "Another GUI Action Is In Progress", NULL, NULL);
        return;
    }

    uint64_t act_start_ms = monotonic_ms();
    FcGuiWindowList wins;
    memset(&wins, 0, sizeof(wins));
    (void)fc_gui_platform_list_windows(&wins);
    uint32_t previous_wid = wins.active_window_id;
    uint32_t current_active_wid = previous_wid;
    bool focus_changed = false;

    /* Pre-action baseline capture when wait.minScreenChangePct > 0 */
    FcGuiRawFrame pre_frame;
    memset(&pre_frame, 0, sizeof(pre_frame));
    bool have_pre_frame = false;
    if (wait_spec.enabled && wait_spec.min_screen_change_pct > 0.0) {
        FcGuiCaptureOpts bcap;
        init_default_capture_opts(&bcap);
        bcap.max_width = 720u;
        if (wait_spec.window_id > 0u) {
            bcap.target = FC_CAP_WINDOW;
            bcap.window_id = wait_spec.window_id;
        }
        if (capture_and_prepare_frame(&bcap, &pre_frame) == FC_GUI_OK) {
            have_pre_frame = true;
        }
    }

    FcGuiStepReport reports[FC_GUI_MAX_BATCH_STEPS];
    memset(reports, 0, sizeof(reports));
    char *clip_results[FC_GUI_MAX_BATCH_STEPS];
    memset(clip_results, 0, sizeof(clip_results));

    FcGuiStatus fail_st = FC_GUI_OK;
    char fail_detail[FC_GUI_ERR_CAP] = "";
    char fail_snap[FC_GUI_SNAP_ID_CAP] = "";
    FcGuiModalList blocking_modals;
    memset(&blocking_modals, 0, sizeof(blocking_modals));

    for (size_t i = 0u; i < step_count; i++) {
        FcGuiActionStep *s = &steps[i];
        FcGuiStepReport *rep = &reports[i];

        FcGuiSnapshotSlot *pinned = NULL;
        FcGuiAxTree rebound_tree;
        memset(&rebound_tree, 0, sizeof(rebound_tree));
        bool have_rebound = false;
        const FcGuiAxNode *target_node = NULL;
        uint32_t target_wid = s->window_id;
        double hx = 0.0, hy = 0.0;
        bool have_point = false;
        const char *text_match_method = NULL;
        bool is_pointer_text_target =
            (s->kind == FC_GUI_ACT_CLICK || s->kind == FC_GUI_ACT_DOUBLE_CLICK ||
             s->kind == FC_GUI_ACT_RIGHT_CLICK || s->kind == FC_GUI_ACT_HOVER) &&
            s->ref[0] == '\0' && !s->has_point && s->text != NULL && s->text[0] != '\0';

        /* Step 1: Resolve ref, point, or text target (AX match -> OCR fallback) */
        if (s->ref[0] != '\0') {
            pinned = engine_pin_snapshot(eng, s->snapshot_id, true, false);
            if (!pinned) {
                fail_st = FC_GUI_ERR_SNAPSHOT_EXPIRED;
                (void)snprintf(fail_snap, sizeof(fail_snap), "%s", s->snapshot_id);
                (void)snprintf(fail_detail, sizeof(fail_detail),
                               "Snapshot %s Expired Or Not Found", s->snapshot_id[0] ? s->snapshot_id : "(latest)");
                break;
            }
            const FcGuiAxNode *snap_node = NULL;
            for (uint32_t n = 0u; n < pinned->ax_tree.count; n++) {
                if (strcmp(pinned->ax_tree.nodes[n].ref, s->ref) == 0) {
                    snap_node = &pinned->ax_tree.nodes[n];
                    break;
                }
            }
            if (!snap_node) {
                engine_unpin_snapshot(eng, pinned);
                fail_st = FC_GUI_ERR_STALE_REF;
                (void)snprintf(fail_snap, sizeof(fail_snap), "%s", s->snapshot_id);
                (void)snprintf(fail_detail, sizeof(fail_detail), "Ref %s Not Found In Snapshot", s->ref);
                break;
            }

            if (target_wid == 0u) target_wid = pinned->ax_tree.window_id;

            FcGuiRect live_bounds = snap_node->bounds;
            uint32_t live_states = snap_node->states;
            FcGuiStatus vst = fc_gui_platform_ax_validate_ref(snap_node, &live_bounds, &live_states);
            if (vst == FC_GUI_OK) {
                target_node = snap_node;
            } else if (s->rebind) {
                uint32_t ridx = 0u;
                if (try_semantic_rebind(&pinned->ax_tree, snap_node, &rebound_tree, &ridx)) {
                    have_rebound = true;
                    target_node = &rebound_tree.nodes[ridx];
                    live_bounds = target_node->bounds;
                    live_states = target_node->states;
                    rep->rebound = true;
                } else {
                    engine_unpin_snapshot(eng, pinned);
                    fail_st = FC_GUI_ERR_STALE_REF;
                    (void)snprintf(fail_snap, sizeof(fail_snap), "%s", pinned->snapshot_id);
                    (void)snprintf(fail_detail, sizeof(fail_detail),
                                   "Element %s Is Stale And Unique Semantic Rebind Failed", s->ref);
                    break;
                }
            } else {
                engine_unpin_snapshot(eng, pinned);
                fail_st = FC_GUI_ERR_STALE_REF;
                (void)snprintf(fail_snap, sizeof(fail_snap), "%s", pinned->snapshot_id);
                (void)snprintf(fail_detail, sizeof(fail_detail), "Element %s Is Stale", s->ref);
                break;
            }

            if ((live_states & FC_STATE_OFFSCREEN) != 0u) {
                fc_gui_ax_tree_free(&rebound_tree);
                engine_unpin_snapshot(eng, pinned);
                fail_st = FC_GUI_ERR_NOT_ACTIONABLE;
                (void)snprintf(fail_detail, sizeof(fail_detail), "Element %s Is Offscreen", s->ref);
                break;
            }
            if (snap_node->states != 0u && (live_states & FC_STATE_ENABLED) == 0u &&
                (s->kind == FC_GUI_ACT_CLICK || s->kind == FC_GUI_ACT_DOUBLE_CLICK ||
                 s->kind == FC_GUI_ACT_TYPE || s->kind == FC_GUI_ACT_SET_VALUE ||
                 s->kind == FC_GUI_ACT_AX_ACTION)) {
                fc_gui_ax_tree_free(&rebound_tree);
                engine_unpin_snapshot(eng, pinned);
                fail_st = FC_GUI_ERR_NOT_ACTIONABLE;
                (void)snprintf(fail_detail, sizeof(fail_detail), "Element %s Is Disabled", s->ref);
                break;
            }
            if (!s->allow_moved && !rep->rebound &&
                snap_node->bounds.w > 0.0 && snap_node->bounds.h > 0.0 &&
                live_bounds.w > 0.0 && live_bounds.h > 0.0) {
                double old_cx = snap_node->bounds.x + snap_node->bounds.w * 0.5;
                double old_cy = snap_node->bounds.y + snap_node->bounds.h * 0.5;
                double new_cx = live_bounds.x + live_bounds.w * 0.5;
                double new_cy = live_bounds.y + live_bounds.h * 0.5;
                if (fabs(new_cx - old_cx) > 64.0 || fabs(new_cy - old_cy) > 64.0) {
                    fc_gui_ax_tree_free(&rebound_tree);
                    engine_unpin_snapshot(eng, pinned);
                    fail_st = FC_GUI_ERR_STALE_REF;
                    (void)snprintf(fail_snap, sizeof(fail_snap), "%s", pinned->snapshot_id);
                    (void)snprintf(fail_detail, sizeof(fail_detail),
                                   "Element %s Moved Since Snapshot (Pass allowMoved:true To Override)", s->ref);
                    break;
                }
            }

            if (live_bounds.w > 0.0 && live_bounds.h > 0.0) {
                hx = live_bounds.x + live_bounds.w * 0.5;
                hy = live_bounds.y + live_bounds.h * 0.5;
                have_point = true;
            }
        } else if (s->has_point) {
            if (s->space == FC_GUI_SPACE_HOST) {
                hx = s->x;
                hy = s->y;
                have_point = true;
            } else {
                pinned = engine_pin_snapshot(eng, s->snapshot_id, false, true);
                if (!pinned) {
                    fail_st = FC_GUI_ERR_SNAPSHOT_EXPIRED;
                    (void)snprintf(fail_snap, sizeof(fail_snap), "%s", s->snapshot_id);
                    (void)snprintf(fail_detail, sizeof(fail_detail),
                                   "Snapshot Required For Non-Host Coordinates");
                    break;
                }
                if (!fc_gui_transform_to_host(&pinned->transform, s->space, s->x, s->y, &hx, &hy)) {
                    engine_unpin_snapshot(eng, pinned);
                    fail_st = FC_GUI_ERR_INVALID;
                    (void)snprintf(fail_detail, sizeof(fail_detail), "Coordinate Transform Failed");
                    break;
                }
                if (target_wid == 0u) target_wid = pinned->transform.window_id;
                have_point = true;
            }
        } else if (is_pointer_text_target) {
            /* 1a. Try AX text match first (snapshot if provided, else live AX tree) */
            bool matched = false;
            FcGuiRect matched_bounds;
            memset(&matched_bounds, 0, sizeof(matched_bounds));
            uint32_t matched_idx = 0u;

            if (s->snapshot_id[0] != '\0') {
                pinned = engine_pin_snapshot(eng, s->snapshot_id, true, false);
                if (pinned && match_ax_tree_by_text(&pinned->ax_tree, s->text, &matched_bounds, &matched_idx)) {
                    target_node = &pinned->ax_tree.nodes[matched_idx];
                    if (target_wid == 0u) target_wid = pinned->ax_tree.window_id;
                    matched = true;
                    text_match_method = "ax_text_match";
                } else if (pinned) {
                    engine_unpin_snapshot(eng, pinned);
                    pinned = NULL;
                }
            }
            if (!matched) {
                FcGuiAxQuery axq;
                init_default_ax_query(&axq);
                axq.window_id = target_wid;
                axq.mode = FC_AX_MODE_COMPACT;
                axq.max_nodes = FC_GUI_MAX_AX_NODES;
                if (fc_gui_platform_ax_snapshot(&axq, &rebound_tree) == FC_GUI_OK) {
                    normalize_ax_tree(&rebound_tree);
                    if (match_ax_tree_by_text(&rebound_tree, s->text, &matched_bounds, &matched_idx)) {
                        have_rebound = true;
                        target_node = &rebound_tree.nodes[matched_idx];
                        if (target_wid == 0u) target_wid = rebound_tree.window_id;
                        matched = true;
                        text_match_method = "ax_text_match";
                    } else {
                        fc_gui_ax_tree_free(&rebound_tree);
                    }
                } else {
                    fc_gui_ax_tree_free(&rebound_tree);
                }
            }

            /* 1b. Fallback to native OS OCR match if AX did not match */
            if (!matched) {
                FcGuiStatus sec_st = check_ocr_window_security(target_wid, &blocking_modals);
                if (sec_st != FC_GUI_OK) {
                    fail_st = sec_st;
                    (void)snprintf(fail_detail, sizeof(fail_detail),
                                   "OCR Text Targeting Blocked On Secure Application");
                    break;
                }
                FcGuiCaptureOpts ocap;
                init_default_capture_opts(&ocap);
                ocap.max_width = 0u;
                if (target_wid > 0u) {
                    ocap.target = FC_CAP_WINDOW;
                    ocap.window_id = target_wid;
                }
                FcGuiRawFrame oframe;
                if (capture_and_prepare_frame(&ocap, &oframe) == FC_GUI_OK) {
                    FcGuiOcrResult ores;
                    memset(&ores, 0, sizeof(ores));
                    if (fc_gui_platform_ocr(&oframe, false, NULL, &ores) == FC_GUI_OK) {
                        if (match_ocr_result_by_text(&ores, s->text, &matched_bounds, NULL)) {
                            matched = true;
                            text_match_method = "ocr_text_match";
                        }
                    }
                    fc_gui_ocr_result_free(&ores);
                    fc_gui_raw_frame_free(&oframe);
                }
            }

            if (!matched) {
                fail_st = FC_GUI_ERR_NOT_FOUND;
                (void)snprintf(fail_detail, sizeof(fail_detail),
                               "Text Target \"%s\" Not Found Via AX Or OCR", s->text);
                break;
            }
            hx = matched_bounds.x + matched_bounds.w * 0.5;
            hy = matched_bounds.y + matched_bounds.h * 0.5;
            have_point = true;
        }

        /* Step 2: Modal-blocked 409 guard (skipped for sleep/clipboard/focus or when explicitly targeting the modal) */
        bool mutating_ui = (s->kind != FC_GUI_ACT_SLEEP &&
                            s->kind != FC_GUI_ACT_CLIPBOARD_GET &&
                            s->kind != FC_GUI_ACT_CLIPBOARD_SET &&
                            s->kind != FC_GUI_ACT_FOCUS_WINDOW);
        if (mutating_ui && !ignore_modal) {
            FcGuiModalList mlist;
            memset(&mlist, 0, sizeof(mlist));
            (void)fc_gui_platform_detect_modals(target_wid ? target_wid : current_active_wid, &mlist);
            if (mlist.count > 0u && !is_modal_targeted(&mlist, target_wid, have_point, hx, hy)) {
                blocking_modals = mlist;
                fc_gui_ax_tree_free(&rebound_tree);
                engine_unpin_snapshot(eng, pinned);
                fail_st = FC_GUI_ERR_MODAL_BLOCKED;
                (void)snprintf(fail_detail, sizeof(fail_detail),
                               "Action Blocked By Active Modal (%s)",
                               mlist.items[0].title[0] ? mlist.items[0].title : mlist.items[0].kind);
                break;
            }
        }

        rep->resolved_host_x = hx;
        rep->resolved_host_y = hy;

        /* Step 3: Execute action */
        FcGuiStatus st = FC_GUI_OK;
        switch (s->kind) {
            case FC_GUI_ACT_CLICK:
            case FC_GUI_ACT_DOUBLE_CLICK:
            case FC_GUI_ACT_RIGHT_CLICK: {
                bool can_try_ax = (target_node != NULL && s->mode != FC_INPUT_HARDWARE &&
                                   s->button == MD_BTN_LEFT && s->click_count == 1u && s->modifiers == 0u);
                bool done_ax = false;
                if (can_try_ax) {
                    const char *ax_act = (target_node->role == FC_ROLE_CHECKBOX || target_node->role == FC_ROLE_SWITCH)
                                             ? "toggle"
                                             : "press";
                    st = fc_gui_platform_ax_perform(target_node, ax_act, NULL, 0u, rep->method_used);
                    if (st == FC_GUI_OK) {
                        done_ax = true;
                        if (rep->method_used[0] == '\0') (void)snprintf(rep->method_used, sizeof(rep->method_used), "ax_press");
                    } else if (s->mode == FC_INPUT_AX) {
                        break;
                    }
                }
                if (!done_ax) {
                    if (s->mode == FC_INPUT_AX) {
                        st = FC_GUI_ERR_NOT_ACTIONABLE;
                        break;
                    }
                    if (!have_point) {
                        st = FC_GUI_ERR_INVALID;
                        break;
                    }
                    st = ensure_step_focus(focus_policy, target_wid, &current_active_wid, &focus_changed);
                    if (st == FC_GUI_OK) {
                        st = perform_hw_click(hx, hy, s->button, s->click_count, s->modifiers);
                        (void)snprintf(rep->method_used, sizeof(rep->method_used), "hardware_click");
                    }
                }
                if (st == FC_GUI_OK && text_match_method != NULL) {
                    (void)snprintf(rep->method_used, sizeof(rep->method_used), "%s", text_match_method);
                }
                break;
            }
            case FC_GUI_ACT_HOVER:
                if (!have_point) {
                    st = FC_GUI_ERR_INVALID;
                } else {
                    st = fc_gui_platform_mouse_move(hx, hy);
                    (void)snprintf(rep->method_used, sizeof(rep->method_used), "%s",
                                   text_match_method ? text_match_method : "mouse_move");
                }
                break;
            case FC_GUI_ACT_MOUSE_DOWN:
            case FC_GUI_ACT_MOUSE_UP:
                if (!have_point) {
                    st = FC_GUI_ERR_INVALID;
                } else {
                    st = ensure_step_focus(focus_policy, target_wid, &current_active_wid, &focus_changed);
                    if (st == FC_GUI_OK) {
                        st = fc_gui_platform_mouse_button(hx, hy, s->button,
                                                          s->kind == FC_GUI_ACT_MOUSE_DOWN,
                                                          s->click_count, s->modifiers);
                        (void)snprintf(rep->method_used, sizeof(rep->method_used),
                                       s->kind == FC_GUI_ACT_MOUSE_DOWN ? "mouse_down" : "mouse_up");
                    }
                }
                break;
            case FC_GUI_ACT_DRAG: {
                double tx = s->to_x, ty = s->to_y;
                if (!have_point) {
                    st = FC_GUI_ERR_INVALID;
                    break;
                }
                if (s->space != FC_GUI_SPACE_HOST && pinned) {
                    if (!fc_gui_transform_to_host(&pinned->transform, s->space, s->to_x, s->to_y, &tx, &ty)) {
                        st = FC_GUI_ERR_INVALID;
                        break;
                    }
                }
                st = ensure_step_focus(focus_policy, target_wid, &current_active_wid, &focus_changed);
                if (st == FC_GUI_OK) {
                    uint32_t dur = (s->duration_ms > 0u) ? s->duration_ms : 250u;
                    st = fc_gui_platform_mouse_drag(hx, hy, tx, ty, s->button, dur, s->modifiers);
                    (void)snprintf(rep->method_used, sizeof(rep->method_used), "mouse_drag");
                }
                break;
            }
            case FC_GUI_ACT_SCROLL:
                st = ensure_step_focus(focus_policy, target_wid, &current_active_wid, &focus_changed);
                if (st == FC_GUI_OK) {
                    st = fc_gui_platform_scroll(hx, hy, have_point, s->dx, s->dy, s->modifiers);
                    (void)snprintf(rep->method_used, sizeof(rep->method_used), "scroll");
                }
                break;
            case FC_GUI_ACT_SET_VALUE:
                if (!target_node || !s->text) {
                    st = FC_GUI_ERR_INVALID;
                } else {
                    st = fc_gui_platform_ax_perform(target_node, "set_value", s->text, s->text_len, rep->method_used);
                    if (st == FC_GUI_OK && rep->method_used[0] == '\0') {
                        (void)snprintf(rep->method_used, sizeof(rep->method_used), "ax_set_value");
                    }
                }
                break;
            case FC_GUI_ACT_TYPE: {
                if (!s->text) {
                    st = FC_GUI_ERR_INVALID;
                    break;
                }
                if (s->text_method == FC_TEXT_AX_VALUE) {
                    if (!target_node) {
                        st = FC_GUI_ERR_NOT_ACTIONABLE;
                        break;
                    }
                    st = fc_gui_platform_ax_perform(target_node, "set_value", s->text, s->text_len, rep->method_used);
                    if (st == FC_GUI_OK && s->submit) {
                        st = fc_gui_platform_key_combo(0x24u, 0u);
                    }
                    break;
                }
                if (target_node && (target_node->states & FC_STATE_PASSWORD) != 0u) {
                    s->sensitive = true;
                }
                st = ensure_step_focus(focus_policy, target_wid, &current_active_wid, &focus_changed);
                if (st == FC_GUI_OK && target_node) {
                    char fm[32] = "";
                    if (fc_gui_platform_ax_perform(target_node, "focus", NULL, 0u, fm) != FC_GUI_OK && have_point) {
                        (void)perform_hw_click(hx, hy, MD_BTN_LEFT, 1u, 0u);
                    }
                } else if (st == FC_GUI_OK && have_point) {
                    st = perform_hw_click(hx, hy, MD_BTN_LEFT, 1u, 0u);
                }
                if (st == FC_GUI_OK && s->clear_first) {
                    (void)fc_gui_platform_key_combo(0x00u, FC_MOD_PRIMARY); /* primary+a */
                    (void)fc_gui_platform_key_combo(0x33u, 0u);             /* backspace */
                }
                if (st == FC_GUI_OK) {
                    st = fc_gui_platform_type_text(s->text, s->text_len, s->text_method,
                                                   s->sensitive, rep->method_used);
                }
                if (st == FC_GUI_OK && s->submit) {
                    st = fc_gui_platform_key_combo(0x24u, 0u); /* enter */
                }
                break;
            }
            case FC_GUI_ACT_KEY: {
                uint16_t kc = 0u;
                uint8_t kmods = 0u;
                if (!fc_gui_parse_key_combo(s->key_combo, &kc, &kmods)) {
                    st = FC_GUI_ERR_INVALID;
                    break;
                }
                st = ensure_step_focus(focus_policy, target_wid, &current_active_wid, &focus_changed);
                if (st == FC_GUI_OK) {
                    st = fc_gui_platform_key_combo(kc, (uint8_t)(kmods | s->modifiers));
                    (void)snprintf(rep->method_used, sizeof(rep->method_used), "key_combo");
                }
                break;
            }
            case FC_GUI_ACT_FOCUS_WINDOW: {
                uint32_t fwid = s->window_id;
                if (fwid == 0u && s->app_name[0] != '\0') {
                    FcGuiWindowList wl;
                    memset(&wl, 0, sizeof(wl));
                    if (fc_gui_platform_list_windows(&wl) == FC_GUI_OK) {
                        for (uint32_t wi = 0u; wi < wl.count; wi++) {
                            if (strcasecmp(wl.items[wi].app_name, s->app_name) == 0 ||
                                str_contains_ci_gui(wl.items[wi].app_name, s->app_name) ||
                                str_contains_ci_gui(wl.items[wi].title, s->app_name)) {
                                fwid = wl.items[wi].window_id;
                                break;
                            }
                        }
                    }
                }
                if (fwid == 0u) {
                    st = FC_GUI_ERR_NOT_FOUND;
                } else {
                    st = fc_gui_platform_focus_window(fwid, true);
                    if (st == FC_GUI_OK) {
                        current_active_wid = fwid;
                        focus_changed = true;
                        (void)snprintf(rep->method_used, sizeof(rep->method_used), "focus_window");
                    }
                }
                break;
            }
            case FC_GUI_ACT_AX_ACTION:
                if (!target_node) {
                    st = FC_GUI_ERR_INVALID;
                } else {
                    const char *aname = s->ax_action[0] ? s->ax_action : "press";
                    st = fc_gui_platform_ax_perform(target_node, aname, s->text, s->text_len, rep->method_used);
                    if (st == FC_GUI_OK && rep->method_used[0] == '\0') {
                        (void)snprintf(rep->method_used, sizeof(rep->method_used), "ax_%s", aname);
                    }
                }
                break;
            case FC_GUI_ACT_CLIPBOARD_GET: {
                char *ct = NULL;
                size_t cl = 0u;
                st = fc_gui_platform_clipboard_get(&ct, &cl);
                if (st == FC_GUI_OK) {
                    clip_results[i] = ct;
                    (void)snprintf(rep->method_used, sizeof(rep->method_used), "clipboard_get");
                }
                break;
            }
            case FC_GUI_ACT_CLIPBOARD_SET:
                if (!s->text) {
                    st = FC_GUI_ERR_INVALID;
                } else {
                    st = fc_gui_platform_clipboard_set(s->text, s->text_len);
                    (void)snprintf(rep->method_used, sizeof(rep->method_used), "clipboard_set");
                }
                break;
            case FC_GUI_ACT_SLEEP:
                gui_sleep_ms(s->duration_ms);
                (void)snprintf(rep->method_used, sizeof(rep->method_used), "sleep");
                st = FC_GUI_OK;
                break;
            default:
                st = FC_GUI_ERR_INVALID;
                break;
        }

        if (have_rebound) fc_gui_ax_tree_free(&rebound_tree);
        if (pinned) engine_unpin_snapshot(eng, pinned);

        rep->status = st;
        rep->ok = (st == FC_GUI_OK);
        if (st != FC_GUI_OK) {
            fc_gui_platform_release_held_inputs();
            fail_st = st;
            (void)snprintf(fail_detail, sizeof(fail_detail), "Step %zu Failed (%s)",
                           i, fc_gui_status_code_str(st));
            break;
        }
    }

    bool restored_focus = false;
    if (focus_policy == FC_FOCUS_PRESERVE && focus_changed && previous_wid != 0u &&
        previous_wid != current_active_wid) {
        if (fc_gui_platform_focus_window(previous_wid, true) == FC_GUI_OK) {
            restored_focus = true;
        }
    }

    for (size_t i = 0u; i < step_count; i++) {
        free(steps[i].text);
        steps[i].text = NULL;
    }

    if (fail_st != FC_GUI_OK) {
        for (size_t i = 0u; i < step_count; i++) free(clip_results[i]);
        fc_gui_raw_frame_free(&pre_frame);
        pthread_mutex_unlock(&eng->act_mu);
        gui_set_error(resp, fail_st, fail_detail, fail_snap, &blocking_modals);
        return;
    }

    /* Optional compound wait */
    GuiWaitOutcome wout;
    memset(&wout, 0, sizeof(wout));
    if (wait_spec.enabled) {
        execute_wait_loop(hub, &wait_spec, have_pre_frame ? &pre_frame : NULL, &wout);
    }
    fc_gui_raw_frame_free(&pre_frame);

    FcGuiModalList post_modals;
    memset(&post_modals, 0, sizeof(post_modals));
    (void)fc_gui_platform_detect_modals(current_active_wid, &post_modals);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        for (size_t i = 0u; i < step_count; i++) free(clip_results[i]);
        pthread_mutex_unlock(&eng->act_mu);
        gui_set_error(resp, FC_GUI_ERR_NOMEM, "Out Of Memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *rroot = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, rroot);

    uint64_t end_ms = monotonic_ms();
    uint32_t total_elapsed = (end_ms >= act_start_ms) ? (uint32_t)(end_ms - act_start_ms) : 0u;

    bool all_ok = (!wait_spec.enabled || wout.satisfied);
    yyjson_mut_obj_add_bool(doc, rroot, "ok", all_ok);
    if (!all_ok) {
        yyjson_mut_obj_add_str(doc, rroot, "code", fc_gui_status_code_str(FC_GUI_ERR_TIMEOUT));
        yyjson_mut_obj_add_str(doc, rroot, "error", "Wait Condition Timed Out After Action");
    }
    yyjson_mut_obj_add_uint(doc, rroot, "elapsedMs", total_elapsed);
    yyjson_mut_obj_add_uint(doc, rroot, "previousWindowId", previous_wid);
    yyjson_mut_obj_add_bool(doc, rroot, "restoredFocus", restored_focus);

    yyjson_mut_val *res_arr = yyjson_mut_arr(doc);
    for (size_t i = 0u; i < step_count; i++) {
        yyjson_mut_val *ro = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc, ro, "step", i);
        yyjson_mut_obj_add_bool(doc, ro, "ok", reports[i].ok);
        yyjson_mut_obj_add_strcpy(doc, ro, "methodUsed", reports[i].method_used);
        yyjson_mut_val *pt = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_real(doc, pt, "x", reports[i].resolved_host_x);
        yyjson_mut_obj_add_real(doc, pt, "y", reports[i].resolved_host_y);
        yyjson_mut_obj_add_val(doc, ro, "hostPoint", pt);
        yyjson_mut_obj_add_bool(doc, ro, "rebound", reports[i].rebound);
        if (clip_results[i]) {
            yyjson_mut_obj_add_strcpy(doc, ro, "clipboardText", clip_results[i]);
            free(clip_results[i]);
        }
        yyjson_mut_arr_add_val(res_arr, ro);
    }
    yyjson_mut_obj_add_val(doc, rroot, "results", res_arr);

    if (wait_spec.enabled) {
        yyjson_mut_val *wo = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_bool(doc, wo, "satisfied", wout.satisfied);
        yyjson_mut_obj_add_uint(doc, wo, "elapsedMs", wout.elapsed_ms);
        yyjson_mut_obj_add_bool(doc, wo, "settled", wout.settled);
        yyjson_mut_obj_add_real(doc, wo, "changedPct", wout.changed_pct);
        yyjson_mut_obj_add_val(doc, wo, "diffBboxHost", json_rect(doc, &wout.diff_bbox_host));
        yyjson_mut_obj_add_val(doc, rroot, "wait", wo);
    }

    yyjson_mut_obj_add_val(doc, rroot, "modals", json_modals_arr(doc, &post_modals));
    append_return_block(eng, doc, rroot, &ret_spec);

    pthread_mutex_unlock(&eng->act_mu);
    gui_set_json_resp(resp, all_ok ? 200 : 504, doc);
}

/* =========================================================================
 * Endpoint 9: POST /api/gui/wait
 * ========================================================================= */

void handle_gui_wait_post(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (!hub || !req || !resp) return;
    FcGuiEngine *eng = hub_gui(hub);
    if (!eng) {
        gui_set_error(resp, FC_GUI_ERR_UNSUPPORTED, "GUI Engine Unavailable", NULL, NULL);
        return;
    }
    if (!fc_gui_platform_available()) {
        gui_set_error(resp, FC_GUI_ERR_UNSUPPORTED, "GUI Automation Unavailable On This Host", NULL, NULL);
        return;
    }

    FcGuiWaitSpec wait_spec;
    memset(&wait_spec, 0, sizeof(wait_spec));
    FcGuiReturnSpec ret_spec;
    parse_return_spec(NULL, &ret_spec);

    if (req->body && req->body_len > 0u) {
        if (req->body_len > FC_GUI_MAX_BODY_BYTES) {
            gui_set_error(resp, FC_GUI_ERR_INVALID, "Request Body Too Large", NULL, NULL);
            return;
        }
        yyjson_doc *idoc = yyjson_read((const char *)req->body, req->body_len, 0);
        if (!idoc) {
            gui_set_error(resp, FC_GUI_ERR_INVALID, "Invalid JSON", NULL, NULL);
            return;
        }
        yyjson_val *root = yyjson_doc_get_root(idoc);
        if (!root || !yyjson_is_obj(root)) {
            yyjson_doc_free(idoc);
            gui_set_error(resp, FC_GUI_ERR_INVALID, "Expected JSON Object", NULL, NULL);
            return;
        }
        yyjson_val *vw = yyjson_obj_get(root, "wait");
        parse_wait_spec(vw ? vw : root, &wait_spec);
        parse_return_spec(yyjson_obj_get(root, "return"), &ret_spec);
        yyjson_doc_free(idoc);
    } else {
        wait_spec.enabled = true;
        wait_spec.timeout_ms = 3000u;
        wait_spec.settle_ms = 150u;
    }

    if (wait_spec.wait_ocr_appear) {
        FcGuiModalList sec_modals;
        memset(&sec_modals, 0, sizeof(sec_modals));
        FcGuiStatus sec_st = check_ocr_window_security(wait_spec.window_id, &sec_modals);
        if (sec_st != FC_GUI_OK) {
            gui_set_error(resp, sec_st, "OCR Wait Blocked On Secure Or Password Application", NULL, &sec_modals);
            return;
        }
    }

    GuiWaitOutcome wout;
    execute_wait_loop(hub, &wait_spec, NULL, &wout);

    FcGuiModalList modals;
    memset(&modals, 0, sizeof(modals));
    (void)fc_gui_platform_detect_modals(wait_spec.window_id, &modals);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        gui_set_error(resp, FC_GUI_ERR_NOMEM, "Out Of Memory", NULL, NULL);
        return;
    }
    yyjson_mut_val *rroot = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, rroot);
    yyjson_mut_obj_add_bool(doc, rroot, "ok", wout.satisfied);
    if (!wout.satisfied) {
        yyjson_mut_obj_add_str(doc, rroot, "code", fc_gui_status_code_str(FC_GUI_ERR_TIMEOUT));
        yyjson_mut_obj_add_str(doc, rroot, "error", "Wait Condition Timed Out");
    }

    yyjson_mut_val *wo = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, wo, "satisfied", wout.satisfied);
    yyjson_mut_obj_add_uint(doc, wo, "elapsedMs", wout.elapsed_ms);
    yyjson_mut_obj_add_bool(doc, wo, "settled", wout.settled);
    yyjson_mut_obj_add_real(doc, wo, "changedPct", wout.changed_pct);
    yyjson_mut_obj_add_val(doc, wo, "diffBboxHost", json_rect(doc, &wout.diff_bbox_host));
    yyjson_mut_obj_add_val(doc, rroot, "wait", wo);

    yyjson_mut_obj_add_val(doc, rroot, "modals", json_modals_arr(doc, &modals));
    append_return_block(eng, doc, rroot, &ret_spec);

    gui_set_json_resp(resp, wout.satisfied ? 200 : 504, doc);
}
