#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include "codex_internal.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IMMER_MAX_ARRAY_LEN 1000000u
#define IMMER_MAX_ARRAY_GROW 65536u
#define IMMER_MAX_DEPTH 128u

static bool parse_strict_i64(const char *s, size_t len, int64_t *out) {
    if (!s || len == 0 || len > 24) {
        return false;
    }
    char tmp[32];
    memcpy(tmp, s, len);
    tmp[len] = '\0';

    char *p = tmp;
    if (*p == '-') {
        p++;
        if (*p == '\0') {
            return false;
        }
    }
    for (char *q = p; *q != '\0'; q++) {
        if (*q < '0' || *q > '9') {
            return false;
        }
    }

    errno = 0;
    char *end = NULL;
    long long val = strtoll(tmp, &end, 10);
    if (errno != 0 || end != tmp + len) {
        return false;
    }
    *out = (int64_t)val;
    return true;
}

bool immer_path_key(yyjson_val *elem,
                       char *key_buf,
                       size_t key_cap,
                       size_t *out_key_len,
                       int64_t *out_idx,
                       bool *out_numeric) {
    if (!elem || !key_buf || key_cap == 0) {
        return false;
    }
    *out_idx = -1;
    *out_numeric = false;
    *out_key_len = 0;

    if (yyjson_is_str(elem)) {
        const char *s = yyjson_get_str(elem);
        size_t slen = yyjson_get_len(elem);
        if (!s || slen >= key_cap) {
            return false;
        }
        memcpy(key_buf, s, slen);
        key_buf[slen] = '\0';
        *out_key_len = slen;
        int64_t parsed = 0;
        if (parse_strict_i64(s, slen, &parsed)) {
            *out_idx = parsed;
            *out_numeric = true;
        }
        return true;
    }
    if (yyjson_is_sint(elem)) {
        int64_t v = yyjson_get_sint(elem);
        int n = snprintf(key_buf, key_cap, "%lld", (long long)v);
        if (n < 0 || (size_t)n >= key_cap) {
            return false;
        }
        *out_key_len = (size_t)n;
        *out_idx = v;
        *out_numeric = true;
        return true;
    }
    if (yyjson_is_uint(elem)) {
        uint64_t v = yyjson_get_uint(elem);
        int n = snprintf(key_buf, key_cap, "%llu", (unsigned long long)v);
        if (n < 0 || (size_t)n >= key_cap) {
            return false;
        }
        *out_key_len = (size_t)n;
        if (v <= (uint64_t)INT64_MAX) {
            *out_idx = (int64_t)v;
            *out_numeric = true;
        }
        return true;
    }
    if (yyjson_is_real(elem)) {
        double d = yyjson_get_real(elem);
        if (d >= (double)INT64_MIN && d <= (double)INT64_MAX) {
            int64_t v = (int64_t)d;
            if ((double)v == d) {
                int n = snprintf(key_buf, key_cap, "%lld", (long long)v);
                if (n < 0 || (size_t)n >= key_cap) {
                    return false;
                }
                *out_key_len = (size_t)n;
                *out_idx = v;
                *out_numeric = true;
                return true;
            }
        }
    }
    return false;
}

static yyjson_mut_val *clone_patch_value(yyjson_mut_doc *doc, yyjson_val *val) {
    if (!val) {
        return yyjson_mut_null(doc);
    }
    return yyjson_val_mut_copy(doc, val);
}

static bool extract_length_value(yyjson_val *val, int64_t *out_len) {
    if (!val) {
        *out_len = 0;
        return true;
    }
    if (yyjson_is_sint(val)) {
        *out_len = yyjson_get_sint(val);
        return true;
    }
    if (yyjson_is_uint(val)) {
        uint64_t u = yyjson_get_uint(val);
        *out_len = (u > (uint64_t)INT64_MAX) ? INT64_MAX : (int64_t)u;
        return true;
    }
    if (yyjson_is_real(val)) {
        *out_len = (int64_t)yyjson_get_real(val);
        return true;
    }
    *out_len = 0;
    return true;
}

static RelayStatus apply_at(yyjson_mut_doc *doc,
                         yyjson_mut_val *node,
                         yyjson_val *const *path_elems,
                         size_t path_len,
                         size_t depth,
                         const char *op,
                         yyjson_val *value) {
    if (!node || depth >= path_len || depth >= IMMER_MAX_DEPTH) {
        return STATUS_ERR_INVALID;
    }

    char key_stack[512];
    char *key_heap = NULL;
    char *key = key_stack;
    size_t key_cap = sizeof(key_stack);
    size_t key_len = 0;
    int64_t idx = -1;
    bool numeric = false;

    yyjson_val *elem = path_elems[depth];
    if (yyjson_is_str(elem) && yyjson_get_len(elem) >= sizeof(key_stack)) {
        size_t need = yyjson_get_len(elem) + 1;
        key_heap = (char *)malloc(need);
        if (!key_heap) {
            return STATUS_ERR_NOMEM;
        }
        key = key_heap;
        key_cap = need;
    }

    if (!immer_path_key(elem, key, key_cap, &key_len, &idx, &numeric)) {
        free(key_heap);
        return STATUS_ERR_INVALID;
    }

    bool last = (depth + 1 == path_len);
    RelayStatus st = STATUS_OK;

    if (yyjson_mut_is_obj(node)) {
        if (last) {
            if (strcmp(op, "remove") == 0) {
                (void)yyjson_mut_obj_remove_keyn(node, key, key_len);
            } else {
                yyjson_mut_val *vcopy = clone_patch_value(doc, value);
                yyjson_mut_val *kcopy = yyjson_mut_strncpy(doc, key, key_len);
                if (!vcopy || !kcopy || !yyjson_mut_obj_put(node, kcopy, vcopy)) {
                    st = STATUS_ERR_NOMEM;
                }
            }
        } else {
            yyjson_mut_val *child = yyjson_mut_obj_getn(node, key, key_len);
            if (!child) {
                st = STATUS_ERR_NOT_FOUND;
            } else {
                st = apply_at(doc, child, path_elems, path_len, depth + 1, op, value);
            }
        }
        free(key_heap);
        return st;
    }

    if (yyjson_mut_is_arr(node)) {
        if (last && key_len == 6 && memcmp(key, "length", 6) == 0) {
            int64_t target = 0;
            extract_length_value(value, &target);
            if (target < 0) {
                target = 0;
            }
            if ((uint64_t)target > IMMER_MAX_ARRAY_LEN) {
                free(key_heap);
                return STATUS_ERR_INVALID;
            }
            size_t cur_len = yyjson_mut_arr_size(node);
            size_t new_len = (size_t)target;
            if (new_len < cur_len) {
                if (!yyjson_mut_arr_remove_range(node, new_len, cur_len - new_len)) {
                    st = STATUS_ERR_INVALID;
                }
            } else {
                while (yyjson_mut_arr_size(node) < new_len) {
                    yyjson_mut_val *nv = yyjson_mut_null(doc);
                    if (!nv || !yyjson_mut_arr_append(node, nv)) {
                        st = STATUS_ERR_NOMEM;
                        break;
                    }
                }
            }
            free(key_heap);
            return st;
        }

        if (!numeric) {
            if (last && key_len == 1 && key[0] == '-' && strcmp(op, "add") == 0) {
                if (yyjson_mut_arr_size(node) >= IMMER_MAX_ARRAY_LEN) {
                    free(key_heap);
                    return STATUS_ERR_INVALID;
                }
                yyjson_mut_val *vcopy = clone_patch_value(doc, value);
                if (!vcopy || !yyjson_mut_arr_append(node, vcopy)) {
                    st = STATUS_ERR_NOMEM;
                }
                free(key_heap);
                return st;
            }
            free(key_heap);
            return STATUS_ERR_INVALID;
        }

        if (idx < 0 || (uint64_t)idx > IMMER_MAX_ARRAY_LEN) {
            free(key_heap);
            return STATUS_ERR_INVALID;
        }

        size_t uidx = (size_t)idx;
        size_t arr_len = yyjson_mut_arr_size(node);

        if (last) {
            if (strcmp(op, "add") == 0) {
                if (uidx > arr_len || arr_len >= IMMER_MAX_ARRAY_LEN) {
                    st = STATUS_ERR_INVALID;
                } else {
                    yyjson_mut_val *vcopy = clone_patch_value(doc, value);
                    if (!vcopy || !yyjson_mut_arr_insert(node, vcopy, uidx)) {
                        st = STATUS_ERR_NOMEM;
                    }
                }
            } else if (strcmp(op, "remove") == 0) {
                if (uidx >= arr_len) {
                    st = STATUS_ERR_INVALID;
                } else if (!yyjson_mut_arr_remove(node, uidx)) {
                    st = STATUS_ERR_INVALID;
                }
            } else {
                if (uidx >= arr_len) {
                    size_t grow = (uidx - arr_len) + 1;
                    if (grow > IMMER_MAX_ARRAY_GROW || uidx >= IMMER_MAX_ARRAY_LEN) {
                        free(key_heap);
                        return STATUS_ERR_INVALID;
                    }
                    while (yyjson_mut_arr_size(node) <= uidx) {
                        yyjson_mut_val *nv = yyjson_mut_null(doc);
                        if (!nv || !yyjson_mut_arr_append(node, nv)) {
                            free(key_heap);
                            return STATUS_ERR_NOMEM;
                        }
                    }
                }
                yyjson_mut_val *vcopy = clone_patch_value(doc, value);
                if (!vcopy || !yyjson_mut_arr_replace(node, uidx, vcopy)) {
                    st = STATUS_ERR_NOMEM;
                }
            }
            free(key_heap);
            return st;
        }

        if (uidx >= arr_len) {
            free(key_heap);
            return STATUS_ERR_INVALID;
        }
        yyjson_mut_val *child = yyjson_mut_arr_get(node, uidx);
        if (!child) {
            free(key_heap);
            return STATUS_ERR_NOT_FOUND;
        }
        free(key_heap);
        return apply_at(doc, child, path_elems, path_len, depth + 1, op, value);
    }

    free(key_heap);
    return STATUS_ERR_PROTO;
}

bool immer_apply_patch(yyjson_mut_doc *doc,
                          yyjson_mut_val **root_ptr,
                          yyjson_val *patch_obj) {
    if (!doc || !patch_obj || !yyjson_is_obj(patch_obj)) {
        return false;
    }

    yyjson_val *op_val = yyjson_obj_get(patch_obj, "op");
    const char *op = (op_val && yyjson_is_str(op_val)) ? yyjson_get_str(op_val) : "";
    yyjson_val *path_val = yyjson_obj_get(patch_obj, "path");
    yyjson_val *val = yyjson_obj_get(patch_obj, "value");

    yyjson_mut_val *cur_root = (root_ptr && *root_ptr) ? *root_ptr : yyjson_mut_doc_get_root(doc);

    size_t path_len = (path_val && yyjson_is_arr(path_val)) ? yyjson_arr_size(path_val) : 0;
    if (path_len == 0) {
        if (strcmp(op, "replace") == 0 || strcmp(op, "add") == 0) {
            yyjson_mut_val *new_root = clone_patch_value(doc, val);
            if (!new_root) {
                return false;
            }
            if (root_ptr) {
                *root_ptr = new_root;
            }
            yyjson_mut_doc_set_root(doc, new_root);
            return true;
        }
        if (strcmp(op, "remove") == 0) {
            yyjson_mut_val *nv = yyjson_mut_null(doc);
            if (!nv) {
                return false;
            }
            if (root_ptr) {
                *root_ptr = nv;
            }
            yyjson_mut_doc_set_root(doc, nv);
            return true;
        }
        return true;
    }

    if (path_len > IMMER_MAX_DEPTH || !cur_root) {
        return false;
    }

    yyjson_val *elems[IMMER_MAX_DEPTH];
    size_t count = 0;
    size_t arr_idx = 0;
    size_t arr_max = 0;
    yyjson_val *cur = NULL;
    yyjson_arr_foreach(path_val, arr_idx, arr_max, cur) {
        elems[count++] = cur;
    }

    return apply_at(doc, cur_root, elems, count, 0, op, val) == STATUS_OK;
}

bool immer_apply_patches(yyjson_mut_doc *doc,
                            yyjson_mut_val **root_ptr,
                            yyjson_val *patches_arr) {
    if (!doc || !patches_arr || !yyjson_is_arr(patches_arr)) {
        return false;
    }
    size_t i = 0;
    size_t max = 0;
    yyjson_val *patch_obj = NULL;
    yyjson_arr_foreach(patches_arr, i, max, patch_obj) {
        if (!immer_apply_patch(doc, root_ptr, patch_obj)) {
            return false;
        }
    }
    return true;
}

yyjson_mut_doc *immer_compact(yyjson_mut_doc *doc) {
    if (!doc) {
        return NULL;
    }
    yyjson_mut_val *old_root = yyjson_mut_doc_get_root(doc);
    yyjson_mut_doc *fresh = yyjson_mut_doc_new(NULL);
    if (!fresh) {
        return NULL;
    }
    if (old_root) {
        yyjson_mut_val *copied = yyjson_mut_val_mut_copy(fresh, old_root);
        if (!copied) {
            yyjson_mut_doc_free(fresh);
            return NULL;
        }
        yyjson_mut_doc_set_root(fresh, copied);
    }
    yyjson_mut_doc_free(doc);
    return fresh;
}
