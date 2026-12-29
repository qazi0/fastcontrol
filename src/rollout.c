#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include "codex_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <glob.h>
#include <unistd.h>
#endif

#define MAX_OUTPUT_BYTES 1500u
#define MAX_DIFF_BYTES 4000u
#define MAX_ARGS_BYTES 600u
#define MAX_IMAGE_BYTES (25u * 1024u * 1024u)
#define MAX_AUDIO_BYTES (128u * 1024u * 1024u)
#define MAX_MEDIA_ITEMS 12u
#define MAX_MEDIA_DEPTH 8u
#define TAIL_BYTES (2LL * 1024LL * 1024LL)
#define MAX_TAIL_BYTES (64LL * 1024LL * 1024LL)
#define MAX_TURN_DIFF (1024u * 1024u)
#define MAX_JSONL_LINE (192u * 1024u * 1024u)
#define MARKER_MAX_SCAN (64LL * 1024LL * 1024LL)
#define MARKER_CHUNK (256u * 1024u)
#define MARKER_MAX_LINE (1024u * 1024u)
#define TAIL_STATUS_BYTES (256u * 1024u)
#define STATUS_CACHE_CAP 2048u
#define MARKER_CACHE_CAP 512u

/* ============================================================================
 * Small helpers
 * ============================================================================ */

static char *dup_strn(const char *s, size_t len) {
    if (!s) {
        return NULL;
    }
    char *out = (char *)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    if (len > 0) {
        memcpy(out, s, len);
    }
    out[len] = '\0';
    return out;
}

static char *dup_str(const char *s) {
    if (!s) {
        return NULL;
    }
    return dup_strn(s, strlen(s));
}

static char *dup_nonempty(const char *s) {
    if (!s || s[0] == '\0') {
        return NULL;
    }
    return dup_str(s);
}

static bool is_utf8_cont(unsigned char c) {
    return (c & 0xC0u) == 0x80u;
}

static const char *val_str(yyjson_val *obj, const char *key) {
    if (!obj || !yyjson_is_obj(obj)) {
        return "";
    }
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (v && yyjson_is_str(v)) {
        const char *s = yyjson_get_str(v);
        return s ? s : "";
    }
    return "";
}

static bool val_i64(yyjson_val *obj, const char *key, int64_t *out) {
    if (!obj || !yyjson_is_obj(obj)) {
        return false;
    }
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v) {
        return false;
    }
    if (yyjson_is_sint(v)) {
        *out = yyjson_get_sint(v);
        return true;
    }
    if (yyjson_is_uint(v)) {
        uint64_t u = yyjson_get_uint(v);
        *out = (u > (uint64_t)INT64_MAX) ? INT64_MAX : (int64_t)u;
        return true;
    }
    if (yyjson_is_real(v)) {
        *out = (int64_t)yyjson_get_real(v);
        return true;
    }
    return false;
}

static const char *mut_str(yyjson_mut_val *obj, const char *key) {
    if (!obj || !yyjson_mut_is_obj(obj)) {
        return "";
    }
    yyjson_mut_val *v = yyjson_mut_obj_get(obj, key);
    if (v && yyjson_mut_is_str(v)) {
        const char *s = yyjson_mut_get_str(v);
        return s ? s : "";
    }
    return "";
}

static bool mut_i64(yyjson_mut_val *obj, const char *key, int64_t *out) {
    if (!obj || !yyjson_mut_is_obj(obj)) {
        return false;
    }
    yyjson_mut_val *v = yyjson_mut_obj_get(obj, key);
    if (!v) {
        return false;
    }
    if (yyjson_mut_is_sint(v)) {
        *out = yyjson_mut_get_sint(v);
        return true;
    }
    if (yyjson_mut_is_uint(v)) {
        uint64_t u = yyjson_mut_get_uint(v);
        *out = (u > (uint64_t)INT64_MAX) ? INT64_MAX : (int64_t)u;
        return true;
    }
    if (yyjson_mut_is_real(v)) {
        *out = (int64_t)yyjson_mut_get_real(v);
        return true;
    }
    return false;
}

static bool mut_bool(yyjson_mut_val *obj, const char *key, bool *out) {
    if (!obj || !yyjson_mut_is_obj(obj)) {
        return false;
    }
    yyjson_mut_val *v = yyjson_mut_obj_get(obj, key);
    if (!v || !yyjson_mut_is_bool(v)) {
        return false;
    }
    *out = yyjson_mut_get_bool(v);
    return true;
}

static int cmp_cstr_ptr(const void *a, const void *b) {
    const char *const *sa = (const char *const *)a;
    const char *const *sb = (const char *const *)b;
    return strcmp(*sa, *sb);
}

static bool same_stat_file(const struct stat *a, const struct stat *b) {
    if (!a || !b) {
        return false;
    }
    return a->st_dev == b->st_dev &&
           a->st_ino == b->st_ino &&
           a->st_size == b->st_size &&
           STAT_MTIME_SEC(*a) == STAT_MTIME_SEC(*b) &&
           STAT_MTIME_NSEC(*a) == STAT_MTIME_NSEC(*b);
}

/* ============================================================================
 * String truncation and formatting helpers
 * ============================================================================ */

static char *sanitize_owned_utf8(char *s) {
    if (!s) {
        return NULL;
    }
    size_t len = strlen(s);
    char *clean = utf8_sanitize(s, len, NULL);
    if (!clean) {
        return s;
    }
    free(s);
    return clean;
}

char *clip_head(const char *s, size_t max_bytes) {
    if (!s) {
        return dup_str("");
    }
    size_t len = strlen(s);
    if (len <= max_bytes) {
        return sanitize_owned_utf8(dup_strn(s, len));
    }
    size_t cut = max_bytes;
    while (cut > 0 && is_utf8_cont((unsigned char)s[cut])) {
        cut--;
    }
    char suffix[64];
    int sn = snprintf(suffix, sizeof(suffix), "\n\xE2\x80\xA6 (%zu more bytes)", len - cut);
    if (sn < 0) {
        sn = 0;
    }
    char *out = (char *)malloc(cut + (size_t)sn + 1);
    if (!out) {
        return NULL;
    }
    if (cut > 0) {
        memcpy(out, s, cut);
    }
    memcpy(out + cut, suffix, (size_t)sn + 1);
    return sanitize_owned_utf8(out);
}

char *clip_plain(const char *s, size_t max_bytes) {
    if (!s) {
        return dup_str("");
    }
    size_t len = strlen(s);
    if (len <= max_bytes) {
        return sanitize_owned_utf8(dup_strn(s, len));
    }
    size_t cut = max_bytes;
    while (cut > 0 && is_utf8_cont((unsigned char)s[cut])) {
        cut--;
    }
    size_t start = 0;
    while (start < cut && isspace((unsigned char)s[start])) {
        start++;
    }
    while (cut > start && isspace((unsigned char)s[cut - 1])) {
        cut--;
    }
    size_t body_len = cut - start;
    const char *ell = "\xE2\x80\xA6";
    size_t elen = 3;
    char *out = (char *)malloc(body_len + elen + 1);
    if (!out) {
        return NULL;
    }
    if (body_len > 0) {
        memcpy(out, s + start, body_len);
    }
    memcpy(out + body_len, ell, elen + 1);
    return sanitize_owned_utf8(out);
}

char *clip_tail(const char *s, size_t max_bytes) {
    if (!s) {
        return dup_str("");
    }
    size_t len = strlen(s);
    if (len <= max_bytes) {
        return sanitize_owned_utf8(dup_strn(s, len));
    }
    size_t cut = len - max_bytes;
    while (cut < len && is_utf8_cont((unsigned char)s[cut])) {
        cut++;
    }
    char prefix[64];
    int pn = snprintf(prefix, sizeof(prefix), "\xE2\x80\xA6 (%zu earlier bytes)\n", cut);
    if (pn < 0) {
        pn = 0;
    }
    size_t tail_len = len - cut;
    char *out = (char *)malloc((size_t)pn + tail_len + 1);
    if (!out) {
        return NULL;
    }
    memcpy(out, prefix, (size_t)pn);
    if (tail_len > 0) {
        memcpy(out + pn, s + cut, tail_len);
    }
    out[(size_t)pn + tail_len] = '\0';
    return sanitize_owned_utf8(out);
}

char *extract_shell_script(const char *cmd) {
    if (!cmd) {
        return dup_str("");
    }
    static const char *const prefixes[] = {
        "/bin/zsh -lc ",
        "/bin/bash -lc ",
        "bash -lc ",
        "zsh -lc ",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        size_t plen = strlen(prefixes[i]);
        if (strncmp(cmd, prefixes[i], plen) == 0) {
            const char *s = cmd + plen;
            size_t slen = strlen(s);
            if (slen >= 2 && (s[0] == '\'' || s[0] == '"') && s[slen - 1] == s[0]) {
                s++;
                slen -= 2;
                StrBuf b;
                strbuf_init(&b);
                for (size_t j = 0; j < slen; j++) {
                    if (j + 3 < slen &&
                        s[j] == '\'' && s[j + 1] == '\\' && s[j + 2] == '\'' && s[j + 3] == '\'') {
                        strbuf_append(&b, "'", 1);
                        j += 3;
                    } else {
                        strbuf_append(&b, &s[j], 1);
                    }
                }
                if (!b.data) {
                    return dup_str("");
                }
                return b.data;
            }
            return dup_strn(s, slen);
        }
    }
    return dup_str(cmd);
}

char *humanize_label(const char *s) {
    if (!s || s[0] == '\0') {
        return dup_str("");
    }
    StrBuf b;
    strbuf_init(&b);
    size_t len = strlen(s);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (i > 0 && c >= 'A' && c <= 'Z') {
            strbuf_append(&b, " ", 1);
        }
        if (i == 0 && c >= 'a' && c <= 'z') {
            c = (unsigned char)(c - ('a' - 'A'));
        }
        char ch = (char)c;
        strbuf_append(&b, &ch, 1);
    }
    return b.data ? b.data : dup_str("");
}

char *error_text(const char *s) {
    if (!s || s[0] == '\0') {
        return dup_str("");
    }
    size_t len = strlen(s);
    yyjson_doc *doc = yyjson_read(s, len, 0);
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (root && yyjson_is_obj(root)) {
            yyjson_val *err_obj = yyjson_obj_get(root, "error");
            const char *msg = val_str(err_obj, "message");
            if (msg[0] != '\0') {
                char *out = dup_str(msg);
                yyjson_doc_free(doc);
                return out;
            }
            msg = val_str(root, "message");
            if (msg[0] != '\0') {
                char *out = dup_str(msg);
                yyjson_doc_free(doc);
                return out;
            }
        }
        yyjson_doc_free(doc);
    }
    return dup_strn(s, len);
}

char *prefix_lines(const char *s, const char *pre) {
    if (!s) {
        return dup_str("");
    }
    if (!pre) {
        pre = "";
    }
    size_t len = strlen(s);
    while (len > 0 && s[len - 1] == '\n') {
        len--;
    }
    StrBuf b;
    strbuf_init(&b);
    size_t pos = 0;
    for (;;) {
        const char *nl = (const char *)memchr(s + pos, '\n', len - pos);
        size_t line_len = nl ? (size_t)(nl - (s + pos)) : (len - pos);
        strbuf_append_str(&b, pre);
        if (line_len > 0) {
            strbuf_append(&b, s + pos, line_len);
        }
        strbuf_append(&b, "\n", 1);
        if (!nl) {
            break;
        }
        pos = (size_t)(nl - s) + 1;
    }
    return b.data ? b.data : dup_str("");
}

static char *compact_json_val(yyjson_val *v, size_t max_bytes) {
    if (!v || yyjson_is_null(v)) {
        return dup_str("");
    }
    char *raw = yyjson_val_write(v, 0, NULL);
    if (!raw) {
        return dup_str("");
    }
    char *clipped = clip_head(raw, max_bytes);
    free(raw);
    return clipped;
}

static char *compact_json_mut(yyjson_mut_val *v, size_t max_bytes) {
    if (!v || yyjson_mut_is_null(v)) {
        return dup_str("");
    }
    char *raw = yyjson_mut_val_write(v, 0, NULL);
    if (!raw) {
        return dup_str("");
    }
    char *clipped = clip_head(raw, max_bytes);
    free(raw);
    return clipped;
}

/* ============================================================================
 * Media (image / audio) extraction and local content-addressed cache
 * ============================================================================ */

static const int8_t k_b64_table[256] = {
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
    52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-2,-1,-1,
    -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
    15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
    -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
    41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
};

static uint8_t *base64_decode_bounded(const char *src, size_t max_out, size_t *out_len) {
    *out_len = 0;
    if (!src) {
        return NULL;
    }
    size_t slen = strlen(src);
    if (slen == 0 || slen > (max_out / 3u) * 4u + (max_out / 16u) + 4096u) {
        return NULL;
    }
    size_t alloc_len = (slen / 4u) * 3u + 4u;
    if (alloc_len > max_out + 4u) {
        alloc_len = max_out + 4u;
    }
    uint8_t *dst = (uint8_t *)malloc(alloc_len);
    if (!dst) {
        return NULL;
    }
    size_t dpos = 0;
    uint32_t acc = 0;
    int bits = 0;
    int pad = 0;
    for (size_t i = 0; i < slen; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t') {
            continue;
        }
        int8_t v = k_b64_table[c];
        if (v == -1) {
            free(dst);
            return NULL;
        }
        if (v == -2) {
            pad++;
            if (pad > 2) {
                free(dst);
                return NULL;
            }
            continue;
        }
        if (pad > 0) {
            free(dst);
            return NULL;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (dpos >= max_out) {
                free(dst);
                return NULL;
            }
            dst[dpos++] = (uint8_t)((acc >> bits) & 0xffu);
        }
    }
    *out_len = dpos;
    return dst;
}

static bool detect_image_mime(const uint8_t *b, size_t n) {
    if (n >= 8 && memcmp(b, "\x89PNG\r\n\x1a\n", 8) == 0) {
        return true;
    }
    if (n >= 3 && b[0] == 0xff && b[1] == 0xd8 && b[2] == 0xff) {
        return true;
    }
    if (n >= 6 && (memcmp(b, "GIF87a", 6) == 0 || memcmp(b, "GIF89a", 6) == 0)) {
        return true;
    }
    if (n >= 12 && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WEBP", 4) == 0) {
        return true;
    }
    return false;
}

static bool detect_audio_mime(const uint8_t *b, size_t n) {
    if (n >= 12 && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WAVE", 4) == 0) {
        return true;
    }
    if (n >= 12 && memcmp(b, "FORM", 4) == 0 && memcmp(b + 8, "AIFF", 4) == 0) {
        return true;
    }
    if (n >= 4 && memcmp(b, "fLaC", 4) == 0) {
        return true;
    }
    if (n >= 12 && memcmp(b + 4, "ftyp", 4) == 0) {
        return true;
    }
    if (n >= 3 && memcmp(b, "ID3", 3) == 0) {
        return true;
    }
    if (n >= 4 && memcmp(b, "OggS", 4) == 0) {
        size_t lim = (n < 512) ? n : 512;
        if (memmem(b, lim, "OpusHead", 8) != NULL || memmem(b, lim, "\x01vorbis", 7) != NULL) {
            return true;
        }
    }
    if (n >= 4 && b[0] == 0xff) {
        if ((b[1] & 0xf6u) == 0xf0u) {
            return true;
        }
        if ((b[1] & 0xe0u) == 0xe0u && (b[1] & 0x06u) != 0 &&
            (b[2] & 0xf0u) != 0xf0u && (b[2] & 0xf0u) != 0 && (b[2] & 0x0cu) != 0x0cu) {
            return true;
        }
    }
    return false;
}

static void sha256_hex(const uint8_t *data, size_t len, char out_hex[65]) {
    unsigned char digest[32];
    unsigned int dlen = 0;
    if (EVP_Digest(data, len, digest, &dlen, EVP_sha256(), NULL) != 1 || dlen != 32) {
        memset(digest, 0, sizeof(digest));
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        out_hex[i * 2] = hex[(digest[i] >> 4) & 0x0fu];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0fu];
    }
    out_hex[64] = '\0';
}

static char *cache_media_payload(const char *encoded,
                                 const char *home_dir,
                                 bool is_audio) {
    if (!encoded || encoded[0] == '\0') {
        return NULL;
    }
    size_t max_bytes = is_audio ? MAX_AUDIO_BYTES : MAX_IMAGE_BYTES;
    const char *raw = encoded;
    if (strncmp(encoded, "data:", 5) == 0) {
        const char *comma = strchr(encoded, ',');
        if (!comma) {
            return NULL;
        }
        const char *want_pre = is_audio ? "data:audio/" : "data:image/";
        size_t wlen = strlen(want_pre);
        size_t pre_len = (size_t)(comma - encoded);
        if (pre_len < wlen + 7 || strncmp(encoded, want_pre, wlen) != 0 ||
            memcmp(comma - 7, ";base64", 7) != 0) {
            return NULL;
        }
        raw = comma + 1;
    }

    size_t data_len = 0;
    uint8_t *data = base64_decode_bounded(raw, max_bytes, &data_len);
    if (!data || data_len == 0) {
        free(data);
        return NULL;
    }
    bool ok_mime = is_audio ? detect_audio_mime(data, data_len) : detect_image_mime(data, data_len);
    if (!ok_mime) {
        free(data);
        return NULL;
    }

    const char *home = (home_dir && home_dir[0] != '\0') ? home_dir : NULL;
#ifdef _WIN32
    if (!home || home[0] == '\0') home = getenv("USERPROFILE");
#endif
    if (!home || home[0] == '\0') home = getenv("HOME");
    if (!home || home[0] == '\0') {
        free(data);
        return NULL;
    }

    char hex[65];
    sha256_hex(data, data_len, hex);

    char relay_dir[640];
    char dir[704];
    char path[800];
    snprintf(relay_dir, sizeof(relay_dir), "%s/.fastcontrol", home);
    (void)mkdir(relay_dir, 0700);
    snprintf(dir, sizeof(dir), "%s/%s", relay_dir, is_audio ? "audio" : "images");
    (void)mkdir(dir, 0700);
    snprintf(path, sizeof(path), "%s/%s", dir, hex);

    struct stat st;
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size == data_len) {
        free(data);
        return dup_str(path);
    }

    bool wrote = write_file_atomic(path, data, data_len, 0600);
    free(data);
    if (!wrote) {
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size == data_len) {
            return dup_str(path);
        }
        return NULL;
    }
    return dup_str(path);
}

typedef struct MediaCollector {
    char **items;
    size_t count;
    const char *home_dir;
    bool is_audio;
} MediaCollector;

static bool str_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || needle[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

static bool str_eq_ci(const char *a, const char *b) {
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool has_prefix_ci(const char *s, const char *pre) {
    if (!s || !pre) {
        return false;
    }
    while (*pre != '\0') {
        if (*s == '\0' || tolower((unsigned char)*s) != tolower((unsigned char)*pre)) {
            return false;
        }
        s++;
        pre++;
    }
    return true;
}

static int hex_digit_val(unsigned char c) {
    if (c >= '0' && c <= '9') {
        return (int)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (int)(c - 'a' + 10);
    }
    if (c >= 'A' && c <= 'F') {
        return (int)(c - 'A' + 10);
    }
    return -1;
}

static bool uri_percent_decode(const char *src, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0) {
        return false;
    }
    size_t out = 0;
    for (size_t i = 0; src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '%' && src[i + 1] != '\0' && src[i + 2] != '\0') {
            int hi = hex_digit_val((unsigned char)src[i + 1]);
            int lo = hex_digit_val((unsigned char)src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                unsigned char dec = (unsigned char)((hi << 4) | lo);
                if (dec == 0) {
                    return false;
                }
                c = dec;
                i += 2;
            }
        }
        if (out + 1 >= dst_cap) {
            return false;
        }
        dst[out++] = (char)c;
    }
    dst[out] = '\0';
    return true;
}

static void media_collector_add(MediaCollector *mc, const char *src, bool encoded) {
    if (!src || src[0] == '\0' || mc->count >= MAX_MEDIA_ITEMS) {
        return;
    }
    char *owned = NULL;
    const char *final_src = src;
    char literal_path[PATH_MAX];
    char decoded_path[PATH_MAX];
    if (encoded || strncmp(src, "data:", 5) == 0) {
        owned = cache_media_payload(src, mc->home_dir, mc->is_audio);
        if (!owned) {
            return;
        }
        final_src = owned;
    } else if (has_prefix_ci(final_src, "file://localhost/") || has_prefix_ci(final_src, "file://")) {
        const char *raw_path = has_prefix_ci(final_src, "file://localhost/")
                                   ? (final_src + 16)
                                   : (final_src + 7);
        size_t rlen = strlen(raw_path);
        if (rlen == 0 || rlen >= sizeof(literal_path)) {
            return;
        }
        memcpy(literal_path, raw_path, rlen + 1);
        struct stat fst;
        if (stat(literal_path, &fst) == 0) {
            final_src = literal_path;
        } else if (uri_percent_decode(literal_path, decoded_path, sizeof(decoded_path))) {
            final_src = decoded_path;
        } else {
            final_src = literal_path;
        }
    }
    if (final_src[0] != '/' &&
        strncmp(final_src, "https://", 8) != 0 &&
        strncmp(final_src, "http://", 7) != 0) {
        free(owned);
        return;
    }
    for (size_t i = 0; i < mc->count; i++) {
        if (strcmp(mc->items[i], final_src) == 0) {
            free(owned);
            return;
        }
    }
    char **grown = (char **)realloc(mc->items, (mc->count + 1) * sizeof(char *));
    if (!grown) {
        free(owned);
        return;
    }
    mc->items = grown;
    mc->items[mc->count++] = owned ? owned : dup_str(final_src);
}

static void walk_media_val(MediaCollector *mc, yyjson_val *v, unsigned depth) {
    if (!v || depth > MAX_MEDIA_DEPTH || mc->count >= MAX_MEDIA_ITEMS) {
        return;
    }
    if (yyjson_is_arr(v)) {
        size_t i = 0;
        size_t max = 0;
        yyjson_val *child = NULL;
        yyjson_arr_foreach(v, i, max, child) {
            walk_media_val(mc, child, depth + 1);
        }
        return;
    }
    if (yyjson_is_str(v)) {
        const char *s = yyjson_get_str(v);
        size_t slen = yyjson_get_len(v);
        if (!s || slen == 0) {
            return;
        }
        const char *data_pre = mc->is_audio ? "data:audio/" : "data:image/";
        if (strncmp(s, data_pre, strlen(data_pre)) == 0) {
            media_collector_add(mc, s, false);
        } else if (slen < (16u * 1024u * 1024u) && (s[0] == '{' || s[0] == '[')) {
            yyjson_doc *sub = yyjson_read(s, slen, 0);
            if (sub) {
                walk_media_val(mc, yyjson_doc_get_root(sub), depth + 1);
                yyjson_doc_free(sub);
            }
        }
        return;
    }
    if (yyjson_is_obj(v)) {
        const char *typ = val_str(v, "type");
        if (mc->is_audio) {
            if (str_contains_ci(typ, "audio")) {
                static const char *const akeys[] = {
                    "path", "savedPath", "saved_path", "audioUrl", "audio_url", "url"
                };
                for (size_t i = 0; i < sizeof(akeys) / sizeof(akeys[0]); i++) {
                    yyjson_val *kv = yyjson_obj_get(v, akeys[i]);
                    if (kv && yyjson_is_obj(kv)) {
                        media_collector_add(mc, val_str(kv, "url"), false);
                    } else if (kv && yyjson_is_str(kv)) {
                        media_collector_add(mc, yyjson_get_str(kv), false);
                    }
                }
                const char *data = val_str(v, "data");
                if (data[0] != '\0') {
                    media_collector_add(mc, data, true);
                }
            }
        } else {
            if (str_contains_ci(typ, "image")) {
                static const char *const ikeys[] = {
                    "path", "savedPath", "saved_path", "imageUrl", "image_url", "url"
                };
                for (size_t i = 0; i < sizeof(ikeys) / sizeof(ikeys[0]); i++) {
                    yyjson_val *kv = yyjson_obj_get(v, ikeys[i]);
                    if (kv && yyjson_is_obj(kv)) {
                        media_collector_add(mc, val_str(kv, "url"), false);
                    } else if (kv && yyjson_is_str(kv)) {
                        media_collector_add(mc, yyjson_get_str(kv), false);
                    }
                }
                const char *data = val_str(v, "data");
                if (data[0] != '\0') {
                    media_collector_add(mc, data, true);
                }
                if (str_eq_ci(typ, "imagegeneration") &&
                    val_str(v, "savedPath")[0] == '\0' &&
                    val_str(v, "saved_path")[0] == '\0') {
                    media_collector_add(mc, val_str(v, "result"), true);
                }
            }
        }
        static const char *const nest_keys[] = {
            "content", "contentItems", "content_items", "input", "result", "output"
        };
        for (size_t i = 0; i < sizeof(nest_keys) / sizeof(nest_keys[0]); i++) {
            yyjson_val *child = yyjson_obj_get(v, nest_keys[i]);
            if (child) {
                walk_media_val(mc, child, depth + 1);
            }
        }
    }
}

static void walk_media_mut(MediaCollector *mc, yyjson_mut_val *v, unsigned depth) {
    if (!v || depth > MAX_MEDIA_DEPTH || mc->count >= MAX_MEDIA_ITEMS) {
        return;
    }
    if (yyjson_mut_is_arr(v)) {
        size_t i = 0;
        size_t max = 0;
        yyjson_mut_val *child = NULL;
        yyjson_mut_arr_foreach(v, i, max, child) {
            walk_media_mut(mc, child, depth + 1);
        }
        return;
    }
    if (yyjson_mut_is_str(v)) {
        const char *s = yyjson_mut_get_str(v);
        size_t slen = yyjson_mut_get_len(v);
        if (!s || slen == 0) {
            return;
        }
        const char *data_pre = mc->is_audio ? "data:audio/" : "data:image/";
        if (strncmp(s, data_pre, strlen(data_pre)) == 0) {
            media_collector_add(mc, s, false);
        } else if (slen < (16u * 1024u * 1024u) && (s[0] == '{' || s[0] == '[')) {
            yyjson_doc *sub = yyjson_read(s, slen, 0);
            if (sub) {
                walk_media_val(mc, yyjson_doc_get_root(sub), depth + 1);
                yyjson_doc_free(sub);
            }
        }
        return;
    }
    if (yyjson_mut_is_obj(v)) {
        const char *typ = mut_str(v, "type");
        if (mc->is_audio) {
            if (str_contains_ci(typ, "audio")) {
                static const char *const akeys[] = {
                    "path", "savedPath", "saved_path", "audioUrl", "audio_url", "url"
                };
                for (size_t i = 0; i < sizeof(akeys) / sizeof(akeys[0]); i++) {
                    yyjson_mut_val *kv = yyjson_mut_obj_get(v, akeys[i]);
                    if (kv && yyjson_mut_is_obj(kv)) {
                        media_collector_add(mc, mut_str(kv, "url"), false);
                    } else if (kv && yyjson_mut_is_str(kv)) {
                        media_collector_add(mc, yyjson_mut_get_str(kv), false);
                    }
                }
                const char *data = mut_str(v, "data");
                if (data[0] != '\0') {
                    media_collector_add(mc, data, true);
                }
            }
        } else {
            if (str_contains_ci(typ, "image")) {
                static const char *const ikeys[] = {
                    "path", "savedPath", "saved_path", "imageUrl", "image_url", "url"
                };
                for (size_t i = 0; i < sizeof(ikeys) / sizeof(ikeys[0]); i++) {
                    yyjson_mut_val *kv = yyjson_mut_obj_get(v, ikeys[i]);
                    if (kv && yyjson_mut_is_obj(kv)) {
                        media_collector_add(mc, mut_str(kv, "url"), false);
                    } else if (kv && yyjson_mut_is_str(kv)) {
                        media_collector_add(mc, yyjson_mut_get_str(kv), false);
                    }
                }
                const char *data = mut_str(v, "data");
                if (data[0] != '\0') {
                    media_collector_add(mc, data, true);
                }
                if (str_eq_ci(typ, "imagegeneration") &&
                    mut_str(v, "savedPath")[0] == '\0' &&
                    mut_str(v, "saved_path")[0] == '\0') {
                    media_collector_add(mc, mut_str(v, "result"), true);
                }
            }
        }
        static const char *const nest_keys[] = {
            "content", "contentItems", "content_items", "input", "result", "output"
        };
        for (size_t i = 0; i < sizeof(nest_keys) / sizeof(nest_keys[0]); i++) {
            yyjson_mut_val *child = yyjson_mut_obj_get(v, nest_keys[i]);
            if (child) {
                walk_media_mut(mc, child, depth + 1);
            }
        }
    }
}

/* ============================================================================
 * Memory management for wire structs
 * ============================================================================ */

void string_list_free(char **list, size_t count) {
    if (!list) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free(list[i]);
    }
    free(list);
}

static void ask_free(AskPrompt *a) {
    if (!a) {
        return;
    }
    free(a->title);
    string_list_free(a->options, a->opt_count);
    string_list_free(a->descriptions, a->opt_count);
    memset(a, 0, sizeof(*a));
}

void turn_item_free(TurnItem *it) {
    if (!it) {
        return;
    }
    free(it->id);
    free(it->k);
    free(it->text);
    free(it->title);
    free(it->body);
    free(it->status);
    free(it->phase);
    string_list_free(it->images, it->image_count);
    string_list_free(it->audio, it->audio_count);
    free(it->agent_path);
    free(it->agent_id);
    free(it->agent_kind);
    if (it->asks) {
        for (size_t i = 0; i < it->ask_count; i++) {
            ask_free(&it->asks[i]);
        }
        free(it->asks);
    }
    memset(it, 0, sizeof(*it));
}

void rollout_turn_free(Turn *t) {
    if (!t) {
        return;
    }
    free(t->key);
    free(t->turn_id);
    free(t->status);
    free(t->error);
    if (t->items) {
        for (size_t i = 0; i < t->item_count; i++) {
            turn_item_free(&t->items[i]);
        }
        free(t->items);
    }
    memset(t, 0, sizeof(*t));
}

static void question_free(AskQuestion *q) {
    if (!q) {
        return;
    }
    free(q->id);
    free(q->header);
    free(q->question);
    string_list_free(q->options, q->opt_count);
    string_list_free(q->descriptions, q->opt_count);
    memset(q, 0, sizeof(*q));
}

static void request_free(ApprovalRequest *r) {
    if (!r) {
        return;
    }
    free(r->id);
    free(r->method);
    free(r->kind);
    free(r->title);
    free(r->body);
    if (r->questions) {
        for (size_t i = 0; i < r->question_count; i++) {
            question_free(&r->questions[i]);
        }
        free(r->questions);
    }
    memset(r, 0, sizeof(*r));
}

void thread_meta_free(ThreadMeta *m) {
    if (!m) {
        return;
    }
    free(m->provider);
    free(m->permission_mode);
    free(m->title);
    free(m->cwd);
    free(m->branch);
    free(m->model);
    free(m->effort);
    free(m->approval);
    free(m->reviewer);
    free(m->sandbox);
    free(m->mode);
    free(m->runtime);
    free(m->agent_state);
    if (m->requests) {
        for (size_t i = 0; i < m->request_count; i++) {
            request_free(&m->requests[i]);
        }
        free(m->requests);
    }
    memset(m, 0, sizeof(*m));
}

void rollout_status_free(RolloutStatus *st) {
    if (!st) {
        return;
    }
    free(st->last_msg);
    free(st->last_err);
    free(st->activity);
    memset(st, 0, sizeof(*st));
}

void rollout_change_free(RolloutChange *ch) {
    if (!ch) {
        return;
    }
    free(ch->new_turns);
    free(ch->status_turns);
    free(ch->item_deltas);
    memset(ch, 0, sizeof(*ch));
}

/* ============================================================================
 * Wire JSON serialization via yyjson (exact parity with convert.go)
 * ============================================================================ */

static void add_opt_str(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key, const char *val) {
    if (val && val[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, obj, key, val);
    }
}

yyjson_mut_val *turn_item_to_yyjson(yyjson_mut_doc *doc, const TurnItem *it) {
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    if (!obj || !it) {
        return obj;
    }
    yyjson_mut_obj_add_strcpy(doc, obj, "id", it->id ? it->id : "");
    yyjson_mut_obj_add_strcpy(doc, obj, "k", it->k ? it->k : "");
    add_opt_str(doc, obj, "text", it->text);
    add_opt_str(doc, obj, "title", it->title);
    add_opt_str(doc, obj, "body", it->body);
    add_opt_str(doc, obj, "status", it->status);
    if (it->has_exit) {
        yyjson_mut_obj_add_int(doc, obj, "exit", it->exit_code);
    }
    add_opt_str(doc, obj, "phase", it->phase);
    if (it->image_count > 0 && it->images) {
        yyjson_mut_val *arr = yyjson_mut_obj_add_arr(doc, obj, "images");
        for (size_t i = 0; i < it->image_count; i++) {
            if (it->images[i]) {
                yyjson_mut_arr_add_strcpy(doc, arr, it->images[i]);
            }
        }
    }
    if (it->audio_count > 0 && it->audio) {
        yyjson_mut_val *arr = yyjson_mut_obj_add_arr(doc, obj, "audio");
        for (size_t i = 0; i < it->audio_count; i++) {
            if (it->audio[i]) {
                yyjson_mut_arr_add_strcpy(doc, arr, it->audio[i]);
            }
        }
    }
    add_opt_str(doc, obj, "agentPath", it->agent_path);
    add_opt_str(doc, obj, "agentId", it->agent_id);
    add_opt_str(doc, obj, "agentKind", it->agent_kind);
    if (it->ask_count > 0 && it->asks) {
        yyjson_mut_val *aarr = yyjson_mut_obj_add_arr(doc, obj, "asks");
        for (size_t i = 0; i < it->ask_count; i++) {
            const AskPrompt *a = &it->asks[i];
            yyjson_mut_val *aobj = yyjson_mut_arr_add_obj(doc, aarr);
            yyjson_mut_obj_add_strcpy(doc, aobj, "title", a->title ? a->title : "");
            if (a->opt_count > 0) {
                yyjson_mut_val *oarr = yyjson_mut_obj_add_arr(doc, aobj, "options");
                yyjson_mut_val *darr = yyjson_mut_obj_add_arr(doc, aobj, "descriptions");
                for (size_t j = 0; j < a->opt_count; j++) {
                    yyjson_mut_arr_add_strcpy(doc, oarr, (a->options && a->options[j]) ? a->options[j] : "");
                    yyjson_mut_arr_add_strcpy(doc, darr, (a->descriptions && a->descriptions[j]) ? a->descriptions[j] : "");
                }
            }
        }
    }
    return obj;
}

yyjson_mut_val *rollout_turn_to_yyjson(yyjson_mut_doc *doc, const Turn *t) {
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    if (!obj || !t) {
        return obj;
    }
    yyjson_mut_obj_add_strcpy(doc, obj, "key", t->key ? t->key : "");
    if (t->has_diff) {
        yyjson_mut_obj_add_bool(doc, obj, "hasDiff", true);
    }
    add_opt_str(doc, obj, "turnId", t->turn_id);
    add_opt_str(doc, obj, "status", t->status);
    if (t->started_at != 0) {
        yyjson_mut_obj_add_sint(doc, obj, "startedAt", t->started_at);
    }
    if (t->duration_ms != 0) {
        yyjson_mut_obj_add_sint(doc, obj, "durationMs", t->duration_ms);
    }
    add_opt_str(doc, obj, "error", t->error);
    yyjson_mut_val *iarr = yyjson_mut_obj_add_arr(doc, obj, "items");
    for (size_t i = 0; i < t->item_count; i++) {
        yyjson_mut_val *iv = turn_item_to_yyjson(doc, &t->items[i]);
        if (iv) {
            yyjson_mut_arr_append(iarr, iv);
        }
    }
    return obj;
}

static void add_request_option_json(yyjson_mut_doc *doc,
                                    yyjson_mut_val *oarr,
                                    const char *opt_id,
                                    const char *opt_name,
                                    const char *opt_kind) {
    yyjson_mut_val *o = yyjson_mut_arr_add_obj(doc, oarr);
    if (!o) {
        return;
    }
    yyjson_mut_obj_add_strcpy(doc, o, "id", opt_id);
    yyjson_mut_obj_add_strcpy(doc, o, "optionId", opt_id);
    yyjson_mut_obj_add_strcpy(doc, o, "label", opt_name);
    yyjson_mut_obj_add_strcpy(doc, o, "name", opt_name);
    if (opt_kind && opt_kind[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, o, "kind", opt_kind);
    }
}

yyjson_mut_val *thread_meta_to_yyjson(yyjson_mut_doc *doc, const ThreadMeta *m) {
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    if (!obj || !m) {
        return obj;
    }
    if (m->connecting) {
        yyjson_mut_obj_add_bool(doc, obj, "connecting", true);
    }
    add_opt_str(doc, obj, "provider", m->provider);
    add_opt_str(doc, obj, "permissionMode", m->permission_mode);
    yyjson_mut_obj_add_strcpy(doc, obj, "title", m->title ? m->title : "");
    add_opt_str(doc, obj, "cwd", m->cwd);
    add_opt_str(doc, obj, "branch", m->branch);
    add_opt_str(doc, obj, "model", m->model);
    add_opt_str(doc, obj, "effort", m->effort);
    add_opt_str(doc, obj, "approval", m->approval);
    add_opt_str(doc, obj, "reviewer", m->reviewer);
    add_opt_str(doc, obj, "sandbox", m->sandbox);
    if (m->ctx_used != 0) {
        yyjson_mut_obj_add_sint(doc, obj, "ctxUsed", m->ctx_used);
    }
    if (m->ctx_max != 0) {
        yyjson_mut_obj_add_sint(doc, obj, "ctxMax", m->ctx_max);
    }
    if (m->turn_at != 0) {
        yyjson_mut_obj_add_sint(doc, obj, "turnAt", m->turn_at);
    }
    if (m->exec_mode) {
        yyjson_mut_obj_add_bool(doc, obj, "exec", true);
    }
    if (m->has_older) {
        yyjson_mut_obj_add_bool(doc, obj, "hasOlder", true);
    }
    yyjson_mut_obj_add_strcpy(doc, obj, "mode", m->mode ? m->mode : "tail");
    yyjson_mut_obj_add_bool(doc, obj, "running", m->running);
    add_opt_str(doc, obj, "runtime", m->runtime);
    if (m->read_only) {
        yyjson_mut_obj_add_bool(doc, obj, "readOnly", true);
    }
    add_opt_str(doc, obj, "agentState", m->agent_state);
    if (m->request_count > 0 && m->requests) {
        yyjson_mut_val *rarr = yyjson_mut_obj_add_arr(doc, obj, "requests");
        for (size_t i = 0; i < m->request_count; i++) {
            const ApprovalRequest *r = &m->requests[i];
            yyjson_mut_val *robj = yyjson_mut_arr_add_obj(doc, rarr);
            yyjson_mut_obj_add_strcpy(doc, robj, "id", r->id ? r->id : "");
            yyjson_mut_obj_add_strcpy(doc, robj, "method", r->method ? r->method : "");
            yyjson_mut_obj_add_strcpy(doc, robj, "kind", r->kind ? r->kind : "");
            yyjson_mut_obj_add_strcpy(doc, robj, "title", r->title ? r->title : "");
            add_opt_str(doc, robj, "body", r->body);
            if (r->kind && (strcmp(r->kind, "command") == 0 || strcmp(r->kind, "file") == 0)) {
                yyjson_mut_val *opts = yyjson_mut_obj_add_arr(doc, robj, "options");
                if (opts) {
                    add_request_option_json(doc, opts, "accept", "Approve", "allow_once");
                    add_request_option_json(doc, opts, "acceptForSession", "Always", "allow_always");
                    add_request_option_json(doc, opts, "decline", "Decline", "reject_once");
                }
            } else if (r->kind && strcmp(r->kind, "plan") == 0) {
                yyjson_mut_val *opts = yyjson_mut_obj_add_arr(doc, robj, "options");
                if (opts) {
                    add_request_option_json(doc, opts, "accept", "Approve Plan", "allow_once");
                    add_request_option_json(doc, opts, "decline", "Decline", "reject_once");
                }
            }
            if (r->question_count > 0 && r->questions) {
                yyjson_mut_val *qarr = yyjson_mut_obj_add_arr(doc, robj, "questions");
                for (size_t j = 0; j < r->question_count; j++) {
                    const AskQuestion *q = &r->questions[j];
                    yyjson_mut_val *qobj = yyjson_mut_arr_add_obj(doc, qarr);
                    yyjson_mut_obj_add_strcpy(doc, qobj, "id", q->id ? q->id : "");
                    yyjson_mut_obj_add_strcpy(doc, qobj, "header", q->header ? q->header : "");
                    yyjson_mut_obj_add_strcpy(doc, qobj, "question", q->question ? q->question : "");
                    if (q->opt_count > 0) {
                        yyjson_mut_val *oarr = yyjson_mut_obj_add_arr(doc, qobj, "options");
                        yyjson_mut_val *darr = yyjson_mut_obj_add_arr(doc, qobj, "descriptions");
                        for (size_t k = 0; k < q->opt_count; k++) {
                            yyjson_mut_arr_add_strcpy(doc, oarr, (q->options && q->options[k]) ? q->options[k] : "");
                            yyjson_mut_arr_add_strcpy(doc, darr, (q->descriptions && q->descriptions[k]) ? q->descriptions[k] : "");
                        }
                    }
                    if (q->other) {
                        yyjson_mut_obj_add_bool(doc, qobj, "other", true);
                    }
                    if (q->secret) {
                        yyjson_mut_obj_add_bool(doc, qobj, "secret", true);
                    }
                }
            }
        }
    }
    return obj;
}

/* ============================================================================
 * Shared text/asks extraction for immutable and mutable JSON trees
 * ============================================================================ */

static bool is_image_content_type(const char *ty) {
    return strcmp(ty, "image") == 0 ||
           strcmp(ty, "localImage") == 0 ||
           strcmp(ty, "local_image") == 0 ||
           strcmp(ty, "input_image") == 0 ||
           strcmp(ty, "Image") == 0 ||
           strcmp(ty, "LocalImage") == 0;
}

static char *join_texts_val(yyjson_val *parts, const char *key) {
    if (!parts || !yyjson_is_arr(parts)) {
        return dup_str("");
    }
    StrBuf b;
    strbuf_init(&b);
    bool first = true;
    size_t i = 0;
    size_t max = 0;
    yyjson_val *p = NULL;
    yyjson_arr_foreach(parts, i, max, p) {
        const char *piece = NULL;
        if (yyjson_is_str(p)) {
            piece = yyjson_get_str(p);
        } else if (yyjson_is_obj(p)) {
            const char *ty = val_str(p, "type");
            if (is_image_content_type(ty)) {
                piece = "[Image]";
            } else {
                const char *t = val_str(p, key);
                if (t[0] != '\0') {
                    piece = t;
                } else {
                    const char *t2 = val_str(p, "text");
                    if (t2[0] != '\0') {
                        piece = t2;
                    }
                }
            }
        }
        if (piece) {
            if (!first) {
                strbuf_append(&b, "\n", 1);
            }
            strbuf_append_str(&b, piece);
            first = false;
        }
    }
    return b.data ? b.data : dup_str("");
}

static char *join_texts_mut(yyjson_mut_val *parts, const char *key) {
    if (!parts || !yyjson_mut_is_arr(parts)) {
        return dup_str("");
    }
    StrBuf b;
    strbuf_init(&b);
    bool first = true;
    size_t i = 0;
    size_t max = 0;
    yyjson_mut_val *p = NULL;
    yyjson_mut_arr_foreach(parts, i, max, p) {
        const char *piece = NULL;
        if (yyjson_mut_is_str(p)) {
            piece = yyjson_mut_get_str(p);
        } else if (yyjson_mut_is_obj(p)) {
            const char *ty = mut_str(p, "type");
            if (is_image_content_type(ty)) {
                piece = "[Image]";
            } else {
                const char *t = mut_str(p, key);
                if (t[0] != '\0') {
                    piece = t;
                } else {
                    const char *t2 = mut_str(p, "text");
                    if (t2[0] != '\0') {
                        piece = t2;
                    }
                }
            }
        }
        if (piece) {
            if (!first) {
                strbuf_append(&b, "\n", 1);
            }
            strbuf_append_str(&b, piece);
            first = false;
        }
    }
    return b.data ? b.data : dup_str("");
}

static void parse_asks_val(yyjson_val *qs, AskPrompt **out_asks, size_t *out_count) {
    *out_asks = NULL;
    *out_count = 0;
    if (!qs || !yyjson_is_arr(qs)) {
        return;
    }
    size_t n = yyjson_arr_size(qs);
    if (n == 0) {
        return;
    }
    AskPrompt *asks = (AskPrompt *)calloc(n, sizeof(AskPrompt));
    if (!asks) {
        return;
    }
    size_t count = 0;
    size_t i = 0;
    size_t max = 0;
    yyjson_val *q = NULL;
    yyjson_arr_foreach(qs, i, max, q) {
        if (!yyjson_is_obj(q)) {
            continue;
        }
        AskPrompt *a = &asks[count];
        const char *title = val_str(q, "title");
        if (title[0] == '\0') {
            title = val_str(q, "question");
        }
        a->title = dup_str(title);
        yyjson_val *opts = yyjson_obj_get(q, "options");
        if (opts && yyjson_is_arr(opts)) {
            size_t on = yyjson_arr_size(opts);
            if (on > 0) {
                a->options = (char **)calloc(on, sizeof(char *));
                a->descriptions = (char **)calloc(on, sizeof(char *));
                if (a->options && a->descriptions) {
                    size_t oi = 0;
                    size_t omax = 0;
                    yyjson_val *o = NULL;
                    yyjson_arr_foreach(opts, oi, omax, o) {
                        if (yyjson_is_str(o)) {
                            a->options[a->opt_count] = dup_str(yyjson_get_str(o));
                            a->descriptions[a->opt_count] = dup_str("");
                            a->opt_count++;
                        } else if (yyjson_is_obj(o)) {
                            a->options[a->opt_count] = dup_str(val_str(o, "label"));
                            a->descriptions[a->opt_count] = dup_str(val_str(o, "description"));
                            a->opt_count++;
                        }
                    }
                }
            }
        }
        count++;
    }
    if (count == 0) {
        free(asks);
        return;
    }
    *out_asks = asks;
    *out_count = count;
}

static void parse_asks_mut(yyjson_mut_val *qs, AskPrompt **out_asks, size_t *out_count) {
    *out_asks = NULL;
    *out_count = 0;
    if (!qs || !yyjson_mut_is_arr(qs)) {
        return;
    }
    size_t n = yyjson_mut_arr_size(qs);
    if (n == 0) {
        return;
    }
    AskPrompt *asks = (AskPrompt *)calloc(n, sizeof(AskPrompt));
    if (!asks) {
        return;
    }
    size_t count = 0;
    size_t i = 0;
    size_t max = 0;
    yyjson_mut_val *q = NULL;
    yyjson_mut_arr_foreach(qs, i, max, q) {
        if (!yyjson_mut_is_obj(q)) {
            continue;
        }
        AskPrompt *a = &asks[count];
        const char *title = mut_str(q, "title");
        if (title[0] == '\0') {
            title = mut_str(q, "question");
        }
        a->title = dup_str(title);
        yyjson_mut_val *opts = yyjson_mut_obj_get(q, "options");
        if (opts && yyjson_mut_is_arr(opts)) {
            size_t on = yyjson_mut_arr_size(opts);
            if (on > 0) {
                a->options = (char **)calloc(on, sizeof(char *));
                a->descriptions = (char **)calloc(on, sizeof(char *));
                if (a->options && a->descriptions) {
                    size_t oi = 0;
                    size_t omax = 0;
                    yyjson_mut_val *o = NULL;
                    yyjson_mut_arr_foreach(opts, oi, omax, o) {
                        if (yyjson_mut_is_str(o)) {
                            a->options[a->opt_count] = dup_str(yyjson_mut_get_str(o));
                            a->descriptions[a->opt_count] = dup_str("");
                            a->opt_count++;
                        } else if (yyjson_mut_is_obj(o)) {
                            a->options[a->opt_count] = dup_str(mut_str(o, "label"));
                            a->descriptions[a->opt_count] = dup_str(mut_str(o, "description"));
                            a->opt_count++;
                        }
                    }
                }
            }
        }
        count++;
    }
    if (count == 0) {
        free(asks);
        return;
    }
    *out_asks = asks;
    *out_count = count;
}

static char first_char_upper(const char *s) {
    if (!s || s[0] == '\0') {
        return '?';
    }
    return (char)toupper((unsigned char)s[0]);
}

/* ============================================================================
 * Desktop mutable state converters (exact parity with convert.go)
 * ============================================================================ */

yyjson_mut_val *desktop_entities(yyjson_mut_val *state) {
    if (!state || !yyjson_mut_is_obj(state)) {
        return NULL;
    }
    yyjson_mut_val *th = yyjson_mut_obj_get(state, "turnHistory");
    yyjson_mut_val *hist = (th && yyjson_mut_is_obj(th)) ? yyjson_mut_obj_get(th, "history") : NULL;
    yyjson_mut_val *ents = (hist && yyjson_mut_is_obj(hist)) ? yyjson_mut_obj_get(hist, "entitiesByKey") : NULL;
    return (ents && yyjson_mut_is_obj(ents)) ? ents : NULL;
}

bool desktop_turn_order(yyjson_mut_val *state, char ***out_keys, size_t *out_count) {
    *out_keys = NULL;
    *out_count = 0;
    if (!state || !yyjson_mut_is_obj(state)) {
        return true;
    }
    yyjson_mut_val *th = yyjson_mut_obj_get(state, "turnHistory");
    yyjson_mut_val *hist = (th && yyjson_mut_is_obj(th)) ? yyjson_mut_obj_get(th, "history") : NULL;
    if (!hist || !yyjson_mut_is_obj(hist)) {
        return true;
    }

    char **keys = NULL;
    size_t count = 0;
    size_t cap = 0;

    yyjson_mut_val *islands = yyjson_mut_obj_get(hist, "islands");
    if (islands && yyjson_mut_is_arr(islands)) {
        size_t ii = 0;
        size_t imax = 0;
        yyjson_mut_val *isl = NULL;
        yyjson_mut_arr_foreach(islands, ii, imax, isl) {
            if (!yyjson_mut_is_obj(isl)) {
                continue;
            }
            yyjson_mut_val *entries = yyjson_mut_obj_get(isl, "entries");
            if (!entries || !yyjson_mut_is_arr(entries)) {
                continue;
            }
            size_t ei = 0;
            size_t emax = 0;
            yyjson_mut_val *ent = NULL;
            yyjson_mut_arr_foreach(entries, ei, emax, ent) {
                const char *k = mut_str(ent, "key");
                if (k[0] == '\0') {
                    continue;
                }
                if (count == cap) {
                    size_t ncap = cap ? cap * 2 : 16;
                    char **grown = (char **)realloc(keys, ncap * sizeof(char *));
                    if (!grown) {
                        string_list_free(keys, count);
                        return false;
                    }
                    keys = grown;
                    cap = ncap;
                }
                keys[count++] = dup_str(k);
            }
        }
    }

    if (count == 0) {
        yyjson_mut_val *ents = yyjson_mut_obj_get(hist, "entitiesByKey");
        if (ents && yyjson_mut_is_obj(ents)) {
            size_t n = yyjson_mut_obj_size(ents);
            if (n > 0) {
                keys = (char **)malloc(n * sizeof(char *));
                if (!keys) {
                    return false;
                }
                yyjson_mut_obj_iter oiter;
                yyjson_mut_obj_iter_init(ents, &oiter);
                yyjson_mut_val *kval = NULL;
                while ((kval = yyjson_mut_obj_iter_next(&oiter)) != NULL) {
                    const char *ks = yyjson_mut_get_str(kval);
                    if (ks) {
                        keys[count++] = dup_str(ks);
                    }
                }
                if (count > 1) {
                    qsort(keys, count, sizeof(char *), cmp_cstr_ptr);
                }
            }
        }
    }

    *out_keys = keys;
    *out_count = count;
    return true;
}

void desktop_item_from_mut(yyjson_mut_val *raw, const char *home_dir, TurnItem *out) {
    memset(out, 0, sizeof(*out));
    if (!raw || !yyjson_mut_is_obj(raw)) {
        out->k = dup_str("info");
        out->text = dup_str("?");
        return;
    }

    const char *t = mut_str(raw, "type");
    out->id = dup_str(mut_str(raw, "id"));
    out->status = dup_nonempty(mut_str(raw, "status"));

    MediaCollector ic = {NULL, 0, home_dir, false};
    walk_media_mut(&ic, raw, 0);
    out->images = ic.items;
    out->image_count = ic.count;

    MediaCollector ac = {NULL, 0, home_dir, true};
    walk_media_mut(&ac, raw, 0);
    out->audio = ac.items;
    out->audio_count = ac.count;

    if (strcmp(t, "userMessage") == 0) {
        out->k = dup_str("user");
        out->text = join_texts_mut(yyjson_mut_obj_get(raw, "content"), "text");
    } else if (strcmp(t, "steeringUserMessage") == 0) {
        out->k = dup_str("user");
        out->text = join_texts_mut(yyjson_mut_obj_get(raw, "input"), "text");
    } else if (strcmp(t, "agentMessage") == 0) {
        out->k = dup_str("assistant");
        out->text = dup_nonempty(mut_str(raw, "text"));
        out->phase = dup_nonempty(mut_str(raw, "phase"));
        parse_asks_mut(yyjson_mut_obj_get(raw, "questions"), &out->asks, &out->ask_count);
    } else if (strcmp(t, "imageView") == 0 || strcmp(t, "imageGeneration") == 0) {
        out->k = dup_str("image");
        out->title = dup_str(strcmp(t, "imageView") == 0 ? "Viewed Image" : "Generated Image");
    } else if (strcmp(t, "functionCallOutput") == 0) {
        out->k = dup_str("tool");
        out->title = dup_nonempty(mut_str(raw, "name"));
    } else if (strcmp(t, "reasoning") == 0) {
        out->k = dup_str("reasoning");
        out->text = join_texts_mut(yyjson_mut_obj_get(raw, "summary"), "text");
    } else if (strcmp(t, "commandExecution") == 0) {
        out->k = dup_str("cmd");
        char *script = extract_shell_script(mut_str(raw, "command"));
        out->title = clip_head(script ? script : "", 800);
        free(script);
        out->body = clip_tail(mut_str(raw, "aggregatedOutput"), MAX_OUTPUT_BYTES);
        int64_t code = 0;
        if (mut_i64(raw, "exitCode", &code)) {
            out->has_exit = true;
            out->exit_code = (int)code;
        }
    } else if (strcmp(t, "fileChange") == 0) {
        out->k = dup_str("file");
        StrBuf paths_buf;
        StrBuf diffs_buf;
        strbuf_init(&paths_buf);
        strbuf_init(&diffs_buf);
        yyjson_mut_val *changes = yyjson_mut_obj_get(raw, "changes");
        if (changes && yyjson_mut_is_arr(changes)) {
            size_t ci = 0;
            size_t cmax = 0;
            yyjson_mut_val *cm = NULL;
            bool first_path = true;
            yyjson_mut_arr_foreach(changes, ci, cmax, cm) {
                if (!yyjson_mut_is_obj(cm)) {
                    continue;
                }
                const char *kind = "";
                yyjson_mut_val *km = yyjson_mut_obj_get(cm, "kind");
                if (km && yyjson_mut_is_obj(km)) {
                    kind = mut_str(km, "type");
                }
                if (!first_path) {
                    strbuf_append(&paths_buf, "\n", 1);
                }
                char relay_ch[3] = {first_char_upper(kind), ' ', '\0'};
                strbuf_append_str(&paths_buf, relay_ch);
                strbuf_append_str(&paths_buf, mut_str(cm, "path"));
                first_path = false;

                const char *d = mut_str(cm, "diff");
                if (d[0] != '\0') {
                    if ((strcmp(kind, "add") == 0 || strcmp(kind, "delete") == 0) &&
                        strncmp(d, "@@", 2) != 0 && strncmp(d, "---", 3) != 0) {
                        char *prefixed = prefix_lines(d, strcmp(kind, "add") == 0 ? "+" : "-");
                        if (prefixed) {
                            strbuf_append_str(&diffs_buf, prefixed);
                            free(prefixed);
                        }
                    } else {
                        strbuf_append_str(&diffs_buf, d);
                    }
                    strbuf_append(&diffs_buf, "\n", 1);
                }
            }
        }
        out->title = paths_buf.data ? paths_buf.data : dup_str("");
        const char *body_src = (diffs_buf.data && diffs_buf.len > 0)
                                   ? diffs_buf.data
                                   : mut_str(raw, "output");
        out->body = clip_head(body_src ? body_src : "", MAX_DIFF_BYTES);
        strbuf_free(&diffs_buf);
    } else if (strcmp(t, "mcpToolCall") == 0) {
        out->k = dup_str("tool");
        const char *srv = mut_str(raw, "server");
        const char *tool = mut_str(raw, "tool");
        StrBuf tb;
        strbuf_init(&tb);
        strbuf_append_str(&tb, srv);
        strbuf_append(&tb, ".", 1);
        strbuf_append_str(&tb, tool);
        out->title = tb.data ? tb.data : dup_str(".");

        char *args = compact_json_mut(yyjson_mut_obj_get(raw, "arguments"), MAX_ARGS_BYTES);
        yyjson_mut_val *ev = yyjson_mut_obj_get(raw, "error");
        if (ev && !yyjson_mut_is_null(ev)) {
            char *err_s = compact_json_mut(ev, MAX_ARGS_BYTES);
            StrBuf bb;
            strbuf_init(&bb);
            if (args) {
                strbuf_append_str(&bb, args);
            }
            strbuf_append_str(&bb, "\nerror: ");
            if (err_s) {
                strbuf_append_str(&bb, err_s);
            }
            free(args);
            free(err_s);
            out->body = bb.data;
        } else {
            out->body = args;
        }
    } else if (strcmp(t, "dynamicToolCall") == 0 || strcmp(t, "collabAgentToolCall") == 0) {
        out->k = dup_str("tool");
        out->title = dup_nonempty(mut_str(raw, "tool"));
        const char *prompt = mut_str(raw, "prompt");
        if (prompt[0] != '\0') {
            out->body = clip_head(prompt, MAX_ARGS_BYTES);
        }
    } else if (strcmp(t, "webSearch") == 0) {
        out->k = dup_str("search");
        out->title = dup_nonempty(mut_str(raw, "query"));
    } else if (strcmp(t, "subAgentActivity") == 0) {
        out->k = dup_str("agent");
        const char *akind = mut_str(raw, "kind");
        const char *apath = mut_str(raw, "agentPath");
        StrBuf tb;
        strbuf_init(&tb);
        strbuf_append_str(&tb, akind);
        strbuf_append(&tb, " ", 1);
        strbuf_append_str(&tb, apath);
        out->title = tb.data;
        out->agent_path = dup_nonempty(apath);
        out->agent_id = dup_nonempty(mut_str(raw, "agentThreadId"));
    } else if (strcmp(t, "error") == 0) {
        out->k = dup_str("error");
        out->text = dup_nonempty(mut_str(raw, "message"));
    } else if (strcmp(t, "contextCompaction") == 0) {
        out->k = dup_str("info");
        out->text = dup_str("Context compacted");
    } else if (strcmp(t, "steered") == 0) {
        out->k = dup_str("info");
        out->text = dup_str("Steered");
    } else if (strcmp(t, "sleep") == 0) {
        out->k = dup_str("info");
        int64_t dms = 0;
        (void)mut_i64(raw, "durationMs", &dms);
        char buf[64];
        snprintf(buf, sizeof(buf), "Waited %llds", (long long)(dms / 1000));
        out->text = dup_str(buf);
    } else {
        out->k = dup_str("info");
        out->text = humanize_label(t);
    }
}

void desktop_turn_from_mut(const char *key,
                              yyjson_mut_val *raw,
                              const char *home_dir,
                              Turn *out) {
    memset(out, 0, sizeof(*out));
    out->key = dup_str(key ? key : "");
    if (!raw || !yyjson_mut_is_obj(raw)) {
        return;
    }

    out->turn_id = dup_nonempty(mut_str(raw, "turnId"));
    out->status = dup_nonempty(mut_str(raw, "status"));
    (void)mut_i64(raw, "turnStartedAtMs", &out->started_at);
    (void)mut_i64(raw, "durationMs", &out->duration_ms);

    yyjson_mut_val *err_obj = yyjson_mut_obj_get(raw, "error");
    if (err_obj && yyjson_mut_is_obj(err_obj)) {
        out->error = dup_nonempty(mut_str(err_obj, "message"));
    }
    out->has_diff = mut_str(raw, "diff")[0] != '\0';

    yyjson_mut_val *items = yyjson_mut_obj_get(raw, "items");
    size_t n = (items && yyjson_mut_is_arr(items)) ? yyjson_mut_arr_size(items) : 0;
    if (n > 0) {
        out->items = (TurnItem *)calloc(n, sizeof(TurnItem));
        if (out->items) {
            out->item_cap = n;
            size_t ii = 0;
            size_t imax = 0;
            yyjson_mut_val *iv = NULL;
            yyjson_mut_arr_foreach(items, ii, imax, iv) {
                desktop_item_from_mut(iv, home_dir, &out->items[out->item_count]);
                if (out->items[out->item_count].k &&
                    strcmp(out->items[out->item_count].k, "file") == 0) {
                    out->has_diff = true;
                }
                out->item_count++;
            }
        }
    } else {
        yyjson_mut_val *src_input = NULL;
        char *txt = NULL;
        MediaCollector ic = {NULL, 0, home_dir, false};
        MediaCollector ac = {NULL, 0, home_dir, true};
        yyjson_mut_val *params = yyjson_mut_obj_get(raw, "params");
        if (params && yyjson_mut_is_obj(params)) {
            yyjson_mut_val *p_inp = yyjson_mut_obj_get(params, "input");
            if (p_inp) {
                char *t1 = join_texts_mut(p_inp, "text");
                walk_media_mut(&ic, p_inp, 0);
                walk_media_mut(&ac, p_inp, 0);
                if ((t1 && t1[0] != '\0') || ic.count > 0 || ac.count > 0) {
                    txt = t1;
                    src_input = p_inp;
                } else {
                    free(t1);
                }
            }
        }
        if (!src_input) {
            yyjson_mut_val *pg = yyjson_mut_obj_get(raw, "itemsPagination");
            if (pg && yyjson_mut_is_obj(pg)) {
                yyjson_mut_val *pg_inp = yyjson_mut_obj_get(pg, "oldestUserInput");
                if (pg_inp) {
                    char *t2 = join_texts_mut(pg_inp, "text");
                    walk_media_mut(&ic, pg_inp, 0);
                    walk_media_mut(&ac, pg_inp, 0);
                    if ((t2 && t2[0] != '\0') || ic.count > 0 || ac.count > 0) {
                        txt = t2;
                        src_input = pg_inp;
                    } else {
                        free(t2);
                    }
                }
            }
        }
        if (src_input) {
            out->items = (TurnItem *)calloc(1, sizeof(TurnItem));
            if (out->items) {
                out->item_cap = 1;
                out->item_count = 1;
                StrBuf idb;
                strbuf_init(&idb);
                strbuf_append_str(&idb, key ? key : "");
                strbuf_append_str(&idb, ":input");
                out->items[0].id = idb.data;
                out->items[0].k = dup_str("user");
                out->items[0].text = txt;
                out->items[0].images = ic.items;
                out->items[0].image_count = ic.count;
                out->items[0].audio = ac.items;
                out->items[0].audio_count = ac.count;
            } else {
                free(txt);
                string_list_free(ic.items, ic.count);
                string_list_free(ac.items, ac.count);
            }
        } else {
            free(txt);
            string_list_free(ic.items, ic.count);
            string_list_free(ac.items, ac.count);
        }
    }
}

void desktop_meta_from_mut(yyjson_mut_val *state, const char *fallback_title, ThreadMeta *out) {
    memset(out, 0, sizeof(*out));
    out->mode = dup_str("live");

    const char *title = mut_str(state, "title");
    if (title[0] == '\0' && fallback_title) {
        title = fallback_title;
    }
    out->title = dup_str(title);
    out->cwd = dup_nonempty(mut_str(state, "cwd"));
    out->model = dup_nonempty(mut_str(state, "latestModel"));
    out->effort = dup_nonempty(mut_str(state, "latestReasoningEffort"));

    yyjson_mut_val *ts = yyjson_mut_obj_get(state, "latestThreadSettings");
    if (ts && yyjson_mut_is_obj(ts)) {
        const char *m = mut_str(ts, "model");
        if (m[0] != '\0') {
            free(out->model);
            out->model = dup_str(m);
        }
        const char *ef = mut_str(ts, "effort");
        if (ef[0] != '\0') {
            free(out->effort);
            out->effort = dup_str(ef);
        }
        out->approval = dup_nonempty(mut_str(ts, "approvalPolicy"));
        out->reviewer = dup_nonempty(mut_str(ts, "approvalsReviewer"));
        yyjson_mut_val *sp = yyjson_mut_obj_get(ts, "sandboxPolicy");
        if (sp && yyjson_mut_is_obj(sp)) {
            out->sandbox = dup_nonempty(mut_str(sp, "type"));
        }
    }

    yyjson_mut_val *u = yyjson_mut_obj_get(state, "latestTokenUsageInfo");
    if (u && yyjson_mut_is_obj(u)) {
        (void)mut_i64(u, "modelContextWindow", &out->ctx_max);
        yyjson_mut_val *last = yyjson_mut_obj_get(u, "last");
        if (last && yyjson_mut_is_obj(last)) {
            (void)mut_i64(last, "inputTokens", &out->ctx_used);
        }
    }

    yyjson_mut_val *g = yyjson_mut_obj_get(state, "gitInfo");
    if (g && yyjson_mut_is_obj(g)) {
        out->branch = dup_nonempty(mut_str(g, "branch"));
    }

    yyjson_mut_val *tp = yyjson_mut_obj_get(state, "turnsPagination");
    if (tp && yyjson_mut_is_obj(tp)) {
        bool done = true;
        if (mut_bool(tp, "hasLoadedOldest", &done) && !done) {
            out->has_older = true;
        }
    }

    yyjson_mut_val *rs = yyjson_mut_obj_get(state, "threadRuntimeStatus");
    if (rs && yyjson_mut_is_obj(rs)) {
        const char *rt = mut_str(rs, "type");
        out->runtime = dup_nonempty(rt);
        if (strcmp(rt, "active") == 0) {
            out->running = true;
        }
    }

    char **keys = NULL;
    size_t key_count = 0;
    if (desktop_turn_order(state, &keys, &key_count) && key_count > 0) {
        yyjson_mut_val *ents = desktop_entities(state);
        yyjson_mut_val *last_turn = ents ? yyjson_mut_obj_get(ents, keys[key_count - 1]) : NULL;
        if (last_turn && yyjson_mut_is_obj(last_turn)) {
            const char *rt = out->runtime ? out->runtime : "";
            if (strcmp(mut_str(last_turn, "status"), "inProgress") == 0 &&
                strcmp(rt, "idle") != 0 &&
                strcmp(rt, "notLoaded") != 0 &&
                strcmp(rt, "systemError") != 0) {
                out->running = true;
            }
            (void)mut_i64(last_turn, "turnStartedAtMs", &out->turn_at);
        }
    }
    string_list_free(keys, key_count);

    yyjson_mut_val *reqs = yyjson_mut_obj_get(state, "requests");
    if (reqs && yyjson_mut_is_arr(reqs) && yyjson_mut_arr_size(reqs) > 0) {
        size_t rn = yyjson_mut_arr_size(reqs);
        out->requests = (ApprovalRequest *)calloc(rn, sizeof(ApprovalRequest));
        if (out->requests) {
            size_t ri = 0;
            size_t rmax = 0;
            yyjson_mut_val *rm = NULL;
            yyjson_mut_arr_foreach(reqs, ri, rmax, rm) {
                if (!yyjson_mut_is_obj(rm)) {
                    continue;
                }
                ApprovalRequest *req = &out->requests[out->request_count];
                const char *method = mut_str(rm, "method");
                req->method = dup_str(method);

                yyjson_mut_val *idv = yyjson_mut_obj_get(rm, "id");
                if (idv && yyjson_mut_is_str(idv)) {
                    req->id = dup_str(yyjson_mut_get_str(idv));
                } else if (idv && yyjson_mut_is_num(idv)) {
                    int64_t nid = 0;
                    if (yyjson_mut_is_sint(idv)) {
                        nid = yyjson_mut_get_sint(idv);
                    } else if (yyjson_mut_is_uint(idv)) {
                        nid = (int64_t)yyjson_mut_get_uint(idv);
                    } else {
                        nid = (int64_t)yyjson_mut_get_real(idv);
                    }
                    char idbuf[64];
                    snprintf(idbuf, sizeof(idbuf), "%lld", (long long)nid);
                    req->id = dup_str(idbuf);
                } else {
                    req->id = dup_str("");
                }

                yyjson_mut_val *p = yyjson_mut_obj_get(rm, "params");
                if (strstr(method, "commandExecution") != NULL) {
                    req->kind = dup_str("command");
                    req->title = dup_str("Run Command?");
                    char *script = extract_shell_script(mut_str(p, "command"));
                    const char *reason = mut_str(p, "reason");
                    if (reason[0] != '\0') {
                        StrBuf bb;
                        strbuf_init(&bb);
                        if (script) {
                            strbuf_append_str(&bb, script);
                        }
                        strbuf_append_str(&bb, "\n\n");
                        strbuf_append_str(&bb, reason);
                        free(script);
                        req->body = bb.data;
                    } else {
                        req->body = script;
                    }
                } else if (strstr(method, "fileChange") != NULL) {
                    req->kind = dup_str("file");
                    req->title = dup_str("Apply File Changes?");
                    req->body = dup_nonempty(mut_str(p, "reason"));
                } else if (strstr(method, "exitPlanMode") != NULL ||
                           strstr(method, "exit_plan_mode") != NULL) {
                    req->kind = dup_str("plan");
                    req->title = dup_str("Review Plan");
                    const char *plan = mut_str(p, "plan");
                    if (plan[0] == '\0') plan = mut_str(p, "planContent");
                    if (plan[0] == '\0') plan = mut_str(p, "content");
                    if (plan[0] != '\0') {
                        req->body = dup_str(plan);
                    } else {
                        req->body = compact_json_mut(p, 4000);
                    }
                } else if (strstr(method, "requestUserInput") != NULL) {
                    req->kind = dup_str("question");
                    req->title = dup_str("Codex Has A Question");
                    yyjson_mut_val *qs = (p && yyjson_mut_is_obj(p)) ? yyjson_mut_obj_get(p, "questions") : NULL;
                    if (qs && yyjson_mut_is_arr(qs) && yyjson_mut_arr_size(qs) > 0) {
                        size_t qn = yyjson_mut_arr_size(qs);
                        req->questions = (AskQuestion *)calloc(qn, sizeof(AskQuestion));
                        if (req->questions) {
                            size_t qi = 0;
                            size_t qmax = 0;
                            yyjson_mut_val *qm = NULL;
                            yyjson_mut_arr_foreach(qs, qi, qmax, qm) {
                                if (!yyjson_mut_is_obj(qm)) {
                                    continue;
                                }
                                AskQuestion *qq = &req->questions[req->question_count];
                                qq->id = dup_str(mut_str(qm, "id"));
                                qq->header = dup_str(mut_str(qm, "header"));
                                qq->question = dup_str(mut_str(qm, "question"));
                                (void)mut_bool(qm, "isOther", &qq->other);
                                (void)mut_bool(qm, "isSecret", &qq->secret);
                                yyjson_mut_val *opts = yyjson_mut_obj_get(qm, "options");
                                if (opts && yyjson_mut_is_arr(opts) && yyjson_mut_arr_size(opts) > 0) {
                                    size_t on = yyjson_mut_arr_size(opts);
                                    qq->options = (char **)calloc(on, sizeof(char *));
                                    qq->descriptions = (char **)calloc(on, sizeof(char *));
                                    if (qq->options && qq->descriptions) {
                                        size_t oi = 0;
                                        size_t omax = 0;
                                        yyjson_mut_val *om = NULL;
                                        yyjson_mut_arr_foreach(opts, oi, omax, om) {
                                            if (yyjson_mut_is_obj(om)) {
                                                qq->options[qq->opt_count] = dup_str(mut_str(om, "label"));
                                                qq->descriptions[qq->opt_count] = dup_str(mut_str(om, "description"));
                                                qq->opt_count++;
                                            }
                                        }
                                    }
                                }
                                req->question_count++;
                            }
                        }
                    }
                } else {
                    req->kind = dup_str("other");
                    req->title = dup_str(method);
                    req->body = compact_json_mut(p, 1200);
                }
                out->request_count++;
            }
        }
    }
}

char *desktop_turn_diff(yyjson_mut_val *state, const char *key) {
    if (!state || !key) {
        return dup_str("");
    }
    yyjson_mut_val *ents = desktop_entities(state);
    yyjson_mut_val *t = ents ? yyjson_mut_obj_get(ents, key) : NULL;
    if (!t || !yyjson_mut_is_obj(t)) {
        return dup_str("");
    }
    const char *direct = mut_str(t, "diff");
    if (direct[0] != '\0') {
        return dup_str(direct);
    }

    StrBuf b;
    strbuf_init(&b);
    yyjson_mut_val *items = yyjson_mut_obj_get(t, "items");
    if (items && yyjson_mut_is_arr(items)) {
        size_t ii = 0;
        size_t imax = 0;
        yyjson_mut_val *im = NULL;
        yyjson_mut_arr_foreach(items, ii, imax, im) {
            if (!yyjson_mut_is_obj(im) || strcmp(mut_str(im, "type"), "fileChange") != 0) {
                continue;
            }
            yyjson_mut_val *changes = yyjson_mut_obj_get(im, "changes");
            if (!changes || !yyjson_mut_is_arr(changes)) {
                continue;
            }
            size_t ci = 0;
            size_t cmax = 0;
            yyjson_mut_val *cm = NULL;
            yyjson_mut_arr_foreach(changes, ci, cmax, cm) {
                if (!yyjson_mut_is_obj(cm)) {
                    continue;
                }
                const char *d = mut_str(cm, "diff");
                const char *p = mut_str(cm, "path");
                const char *kind = "";
                yyjson_mut_val *km = yyjson_mut_obj_get(cm, "kind");
                if (km && yyjson_mut_is_obj(km)) {
                    kind = mut_str(km, "type");
                }
                if (strncmp(d, "---", 3) != 0 && strncmp(d, "diff ", 5) != 0) {
                    strbuf_append_str(&b, "--- ");
                    strbuf_append_str(&b, p);
                    strbuf_append_str(&b, "\n+++ ");
                    strbuf_append_str(&b, p);
                    strbuf_append(&b, "\n", 1);
                }
                if ((strcmp(kind, "add") == 0 || strcmp(kind, "delete") == 0) &&
                    strncmp(d, "@@", 2) != 0 && strncmp(d, "---", 3) != 0) {
                    char *prefixed = prefix_lines(d, strcmp(kind, "add") == 0 ? "+" : "-");
                    if (prefixed) {
                        strbuf_append_str(&b, prefixed);
                        free(prefixed);
                    }
                } else {
                    strbuf_append_str(&b, d);
                    size_t dlen = strlen(d);
                    if (dlen == 0 || d[dlen - 1] != '\n') {
                        strbuf_append(&b, "\n", 1);
                    }
                }
            }
        }
    }
    return b.data ? b.data : dup_str("");
}

bool desktop_last_turn_id(yyjson_mut_val *state, char *out, size_t cap) {
    if (!out || cap == 0) {
        return false;
    }
    out[0] = '\0';
    char **keys = NULL;
    size_t count = 0;
    if (!desktop_turn_order(state, &keys, &count) || count == 0) {
        string_list_free(keys, count);
        return false;
    }
    yyjson_mut_val *ents = desktop_entities(state);
    yyjson_mut_val *t = ents ? yyjson_mut_obj_get(ents, keys[count - 1]) : NULL;
    const char *tid = mut_str(t, "turnId");
    bool ok = tid[0] != '\0';
    if (ok) {
        snprintf(out, cap, "%s", tid);
    }
    string_list_free(keys, count);
    return ok;
}

/* ============================================================================
 * Rollout JSONL item converter + diff builder
 * ============================================================================ */

static bool rollout_item_from_val(yyjson_val *m, const char *home_dir, TurnItem *out) {
    memset(out, 0, sizeof(*out));
    if (!m || !yyjson_is_obj(m)) {
        return false;
    }
    const char *t = val_str(m, "type");
    out->id = dup_str(val_str(m, "id"));
    out->status = dup_nonempty(val_str(m, "status"));

    MediaCollector ic = {NULL, 0, home_dir, false};
    walk_media_val(&ic, m, 0);
    out->images = ic.items;
    out->image_count = ic.count;

    MediaCollector ac = {NULL, 0, home_dir, true};
    walk_media_val(&ac, m, 0);
    out->audio = ac.items;
    out->audio_count = ac.count;

    if (strcmp(t, "UserMessage") == 0 || strcmp(t, "user_message") == 0) {
        out->k = dup_str("user");
        yyjson_val *content = yyjson_obj_get(m, "content");
        if (content && yyjson_is_arr(content)) {
            out->text = join_texts_val(content, "text");
        } else {
            out->text = dup_str(val_str(m, "text"));
        }
    } else if (strcmp(t, "AgentMessage") == 0 || strcmp(t, "agent_message") == 0) {
        out->k = dup_str("assistant");
        yyjson_val *content = yyjson_obj_get(m, "content");
        if (content && yyjson_is_arr(content)) {
            out->text = join_texts_val(content, "text");
        } else {
            out->text = dup_str(val_str(m, "text"));
        }
        out->phase = dup_nonempty(val_str(m, "phase"));
        parse_asks_val(yyjson_obj_get(m, "questions"), &out->asks, &out->ask_count);
    } else if (strcmp(t, "Reasoning") == 0 || strcmp(t, "reasoning") == 0) {
        out->k = dup_str("reasoning");
        yyjson_val *st = yyjson_obj_get(m, "summary_text");
        if (!st) {
            st = yyjson_obj_get(m, "summary");
        }
        if (st && yyjson_is_arr(st)) {
            out->text = join_texts_val(st, "text");
        } else {
            out->text = dup_str(val_str(m, "text"));
        }
        if (!out->text || out->text[0] == '\0') {
            turn_item_free(out);
            return false;
        }
    } else if (strcmp(t, "CommandExecution") == 0 || strcmp(t, "command_execution") == 0) {
        out->k = dup_str("cmd");
        yyjson_val *carr = yyjson_obj_get(m, "command");
        if (carr && yyjson_is_arr(carr) && yyjson_arr_size(carr) > 0) {
            yyjson_val *last = yyjson_arr_get_last(carr);
            if (last && yyjson_is_str(last)) {
                out->title = clip_head(yyjson_get_str(last), 800);
            }
        } else if (carr && yyjson_is_str(carr)) {
            char *script = extract_shell_script(yyjson_get_str(carr));
            out->title = clip_head(script ? script : "", 800);
            free(script);
        }
        out->body = clip_tail(val_str(m, "aggregated_output"), MAX_OUTPUT_BYTES);
        int64_t code = 0;
        if (val_i64(m, "exit_code", &code)) {
            out->has_exit = true;
            out->exit_code = (int)code;
        }
    } else if (strcmp(t, "FileChange") == 0 || strcmp(t, "file_change") == 0) {
        out->k = dup_str("file");
        yyjson_val *ch = yyjson_obj_get(m, "changes");
        StrBuf diffs_buf;
        strbuf_init(&diffs_buf);
        char **paths = NULL;
        size_t pcount = 0;
        if (ch && yyjson_is_obj(ch)) {
            size_t n = yyjson_obj_size(ch);
            if (n > 0) {
                paths = (char **)malloc(n * sizeof(char *));
                if (paths) {
                    size_t oi = 0;
                    size_t omax = 0;
                    yyjson_val *kval = NULL;
                    yyjson_val *vval = NULL;
                    yyjson_obj_foreach(ch, oi, omax, kval, vval) {
                        const char *p = yyjson_get_str(kval);
                        if (!p) {
                            continue;
                        }
                        const char *ct = val_str(vval, "type");
                        StrBuf pb;
                        strbuf_init(&pb);
                        char chpre[3] = {first_char_upper(ct), ' ', '\0'};
                        strbuf_append_str(&pb, chpre);
                        strbuf_append_str(&pb, p);
                        paths[pcount++] = pb.data;

                        const char *ud = val_str(vval, "unified_diff");
                        if (ud[0] != '\0') {
                            strbuf_append_str(&diffs_buf, ud);
                        } else {
                            strbuf_append_str(&diffs_buf, val_str(vval, "content"));
                        }
                        strbuf_append(&diffs_buf, "\n", 1);
                    }
                    if (pcount > 1) {
                        qsort(paths, pcount, sizeof(char *), cmp_cstr_ptr);
                    }
                }
            }
        }
        StrBuf title_buf;
        strbuf_init(&title_buf);
        for (size_t i = 0; i < pcount; i++) {
            if (i > 0) {
                strbuf_append(&title_buf, "\n", 1);
            }
            if (paths[i]) {
                strbuf_append_str(&title_buf, paths[i]);
            }
        }
        string_list_free(paths, pcount);
        out->title = title_buf.data ? title_buf.data : dup_str("");
        out->body = clip_head(diffs_buf.data ? diffs_buf.data : "", MAX_DIFF_BYTES);
        strbuf_free(&diffs_buf);
    } else if (strcmp(t, "McpToolCall") == 0) {
        out->k = dup_str("tool");
        StrBuf tb;
        strbuf_init(&tb);
        strbuf_append_str(&tb, val_str(m, "server"));
        strbuf_append(&tb, ".", 1);
        strbuf_append_str(&tb, val_str(m, "tool"));
        out->title = tb.data;
        out->body = compact_json_val(yyjson_obj_get(m, "arguments"), MAX_ARGS_BYTES);
    } else if (strcmp(t, "WebSearch") == 0) {
        out->k = dup_str("search");
        out->title = dup_nonempty(val_str(m, "query"));
    } else if (strcmp(t, "SubAgentActivity") == 0) {
        out->k = dup_str("agent");
        const char *akind = val_str(m, "kind");
        const char *apath = val_str(m, "agent_path");
        StrBuf tb;
        strbuf_init(&tb);
        strbuf_append_str(&tb, akind);
        strbuf_append(&tb, " ", 1);
        strbuf_append_str(&tb, apath);
        out->title = tb.data;
        out->agent_path = dup_nonempty(apath);
        out->agent_id = dup_nonempty(val_str(m, "agent_thread_id"));
    } else if (strcmp(t, "ImageView") == 0 || strcmp(t, "ImageGeneration") == 0) {
        out->k = dup_str("image");
        out->title = dup_str(strcmp(t, "ImageView") == 0 ? "Viewed Image" : "Generated Image");
    } else if (strcmp(t, "FunctionCallOutput") == 0 || strcmp(t, "Extension") == 0) {
        if (out->audio_count > 0) {
            out->k = dup_str("tool");
            out->title = dup_str("Audio");
            return true;
        }
        if (out->image_count > 0) {
            out->k = dup_str("image");
            out->title = dup_str("Tool Image");
            return true;
        }
        turn_item_free(out);
        return false;
    } else {
        out->k = dup_str("info");
        out->text = humanize_label(t);
    }
    return true;
}

static char *rollout_diff_from_val(yyjson_val *m) {
    yyjson_val *ch = (m && yyjson_is_obj(m)) ? yyjson_obj_get(m, "changes") : NULL;
    if (!ch || !yyjson_is_obj(ch)) {
        return dup_str("");
    }
    size_t n = yyjson_obj_size(ch);
    if (n == 0) {
        return dup_str("");
    }
    const char **paths = (const char **)malloc(n * sizeof(const char *));
    if (!paths) {
        return dup_str("");
    }
    size_t pcount = 0;
    size_t oi = 0;
    size_t omax = 0;
    yyjson_val *kval = NULL;
    yyjson_val *vval = NULL;
    yyjson_obj_foreach(ch, oi, omax, kval, vval) {
        (void)vval;
        const char *p = yyjson_get_str(kval);
        if (p) {
            paths[pcount++] = p;
        }
    }
    if (pcount > 1) {
        qsort(paths, pcount, sizeof(const char *), cmp_cstr_ptr);
    }

    StrBuf b;
    strbuf_init(&b);
    for (size_t i = 0; i < pcount; i++) {
        const char *p = paths[i];
        yyjson_val *cm = yyjson_obj_get(ch, p);
        const char *ud = val_str(cm, "unified_diff");
        if (ud[0] != '\0') {
            if (strncmp(ud, "---", 3) != 0 && strncmp(ud, "diff ", 5) != 0) {
                strbuf_append_str(&b, "--- ");
                strbuf_append_str(&b, p);
                strbuf_append_str(&b, "\n+++ ");
                strbuf_append_str(&b, p);
                strbuf_append(&b, "\n", 1);
            }
            strbuf_append_str(&b, ud);
        } else {
            const char *kind = val_str(cm, "type");
            strbuf_append_str(&b, "--- ");
            strbuf_append_str(&b, p);
            strbuf_append_str(&b, "\n+++ ");
            strbuf_append_str(&b, p);
            strbuf_append(&b, "\n", 1);
            char *prefixed = prefix_lines(val_str(cm, "content"),
                                             strcmp(kind, "delete") == 0 ? "-" : "+");
            if (prefixed) {
                strbuf_append_str(&b, prefixed);
                free(prefixed);
            }
        }
        if (b.len == 0 || b.data[b.len - 1] != '\n') {
            strbuf_append(&b, "\n", 1);
        }
    }
    free(paths);
    return b.data ? b.data : dup_str("");
}

/* ============================================================================
 * Turn marker backward scan + checkpoint cache (turn_marker.go parity)
 * ============================================================================ */

typedef struct MarkerCacheEntry {
    char *path;
    struct stat st;
    int64_t before;
    unsigned char checkpoint[32];
    char *marker;
    size_t marker_len;
    int64_t marker_end;
    uint64_t used_ms;
} MarkerCacheEntry;

static pthread_mutex_t g_marker_mu = PTHREAD_MUTEX_INITIALIZER;
static MarkerCacheEntry *g_marker_cache = NULL;
static size_t g_marker_count = 0;

static bool compute_marker_checkpoint(int fd, int64_t end_off, unsigned char out_hash[32]) {
    int64_t start = end_off - 128;
    if (start < 0) {
        start = 0;
    }
    size_t want = (size_t)(end_off - start);
    uint8_t buf[128];
    if (want > 0) {
        ssize_t n = pread(fd, buf, want, (off_t)start);
        if (n != (ssize_t)want) {
            return false;
        }
    }
    unsigned int dlen = 0;
    return EVP_Digest(buf, want, out_hash, &dlen, EVP_sha256(), NULL) == 1 && dlen == 32;
}

static char *find_turn_marker_in_fd(int fd, int64_t before, int64_t floor_off,
                                    size_t *out_len, int64_t *out_end) {
    *out_len = 0;
    *out_end = 0;
    if (before <= floor_off) {
        return NULL;
    }
    int64_t min_floor = before - MARKER_MAX_SCAN;
    if (min_floor > floor_off) {
        floor_off = min_floor;
    }

    int64_t end_off = before;
    char *suffix = NULL;
    size_t suffix_len = 0;

    while (end_off > floor_off) {
        int64_t start_off = end_off - (int64_t)MARKER_CHUNK;
        if (start_off < floor_off) {
            start_off = floor_off;
        }
        size_t read_len = (size_t)(end_off - start_off);
        char *buf = (char *)malloc(read_len + suffix_len + 1);
        if (!buf) {
            free(suffix);
            return NULL;
        }
        ssize_t n = pread(fd, buf, read_len, (off_t)start_off);
        if (n <= 0) {
            free(buf);
            free(suffix);
            return NULL;
        }
        size_t total = (size_t)n;
        if (suffix && suffix_len > 0) {
            memcpy(buf + total, suffix, suffix_len);
            total += suffix_len;
        }
        buf[total] = '\0';

        /* Find rightmost newline to drop partial trailing fragment */
        size_t pos = total;
        while (pos > 0 && buf[pos - 1] != '\n') {
            pos--;
        }
        int64_t line_end = start_off + (int64_t)pos;

        while (pos > 0) {
            /* pos points just after a '\n' at buf[pos - 1] */
            size_t nl_idx = pos - 1;
            size_t line_start = nl_idx;
            while (line_start > 0 && buf[line_start - 1] != '\n') {
                line_start--;
            }
            size_t line_len = nl_idx - line_start;
            int64_t this_marker_end = line_end;
            line_end -= (int64_t)(line_len + 1);

            if (line_start == 0 && start_off > 0) {
                /* Leftmost partial line crosses chunk boundary; carry to next iteration */
                break;
            }
            if (line_len > 0 && line_len <= MARKER_MAX_LINE &&
                memmem(buf + line_start, line_len, "\"event_msg\"", 11) != NULL) {
                yyjson_doc *doc = yyjson_read(buf + line_start, line_len, 0);
                if (doc) {
                    yyjson_val *root = yyjson_doc_get_root(doc);
                    if (root && strcmp(val_str(root, "type"), "event_msg") == 0) {
                        yyjson_val *pl = yyjson_obj_get(root, "payload");
                        const char *pt = val_str(pl, "type");
                        if (strcmp(pt, "task_started") == 0 ||
                            strcmp(pt, "task_complete") == 0 ||
                            strcmp(pt, "turn_aborted") == 0) {
                            char *found = dup_strn(buf + line_start, line_len);
                            yyjson_doc_free(doc);
                            free(buf);
                            free(suffix);
                            *out_len = line_len;
                            *out_end = this_marker_end;
                            return found;
                        }
                    }
                    yyjson_doc_free(doc);
                }
            }
            pos = line_start;
        }

        /* Save leftmost partial line as suffix for the preceding chunk */
        size_t first_nl = 0;
        while (first_nl < total && buf[first_nl] != '\n') {
            first_nl++;
        }
        free(suffix);
        suffix = NULL;
        suffix_len = 0;
        if (first_nl < MARKER_MAX_LINE) {
            suffix = (char *)malloc(first_nl + 1);
            if (suffix) {
                memcpy(suffix, buf, first_nl);
                suffix[first_nl] = '\n';
                suffix_len = first_nl + 1;
            }
        }
        free(buf);
        end_off = start_off;
    }

    free(suffix);
    return NULL;
}

static char *previous_turn_marker(int fd, const char *path, int64_t before, size_t *out_len) {
    *out_len = 0;
    struct stat st;
    if (fd < 0 || !path || before <= 0 || fstat(fd, &st) != 0) {
        return NULL;
    }
    if (before > st.st_size) {
        before = st.st_size;
    }

    bool have_valid = false;
    int64_t cached_before = 0;
    int64_t cached_marker_end = 0;
    char *cached_marker = NULL;
    size_t cached_marker_len = 0;

    pthread_mutex_lock(&g_marker_mu);
    MarkerCacheEntry *ent = NULL;
    for (size_t i = 0; i < g_marker_count; i++) {
        if (strcmp(g_marker_cache[i].path, path) == 0) {
            ent = &g_marker_cache[i];
            break;
        }
    }
    if (ent && ent->st.st_dev == st.st_dev && ent->st.st_ino == st.st_ino &&
        st.st_size >= ent->st.st_size) {
        unsigned char sum[32];
        if (compute_marker_checkpoint(fd, ent->before, sum) &&
            memcmp(sum, ent->checkpoint, 32) == 0) {
            have_valid = true;
            cached_before = ent->before;
            cached_marker_end = ent->marker_end;
            if (ent->marker) {
                cached_marker = dup_strn(ent->marker, ent->marker_len);
                cached_marker_len = ent->marker_len;
            }
            ent->used_ms = monotonic_ms();
        }
    }
    pthread_mutex_unlock(&g_marker_mu);

    if (have_valid && before <= cached_before && cached_marker_end <= before) {
        *out_len = cached_marker_len;
        return cached_marker;
    }

    int64_t floor_off = 0;
    if (have_valid && before >= cached_before) {
        floor_off = cached_before - (1024LL * 1024LL);
        if (floor_off < 0) {
            floor_off = 0;
        }
    }

    size_t found_len = 0;
    int64_t found_end = 0;
    char *found = find_turn_marker_in_fd(fd, before, floor_off, &found_len, &found_end);
    if (!found && have_valid && before >= cached_before) {
        found = cached_marker;
        found_len = cached_marker_len;
        found_end = cached_marker_end;
        cached_marker = NULL;
    }
    free(cached_marker);

    if (!have_valid || before >= cached_before) {
        unsigned char sum[32];
        if (compute_marker_checkpoint(fd, before, sum)) {
            pthread_mutex_lock(&g_marker_mu);
            MarkerCacheEntry *slot = NULL;
            for (size_t i = 0; i < g_marker_count; i++) {
                if (strcmp(g_marker_cache[i].path, path) == 0) {
                    slot = &g_marker_cache[i];
                    break;
                }
            }
            if (!slot) {
                if (g_marker_count >= MARKER_CACHE_CAP) {
                    size_t oldest = 0;
                    for (size_t i = 1; i < g_marker_count; i++) {
                        if (g_marker_cache[i].used_ms < g_marker_cache[oldest].used_ms) {
                            oldest = i;
                        }
                    }
                    free(g_marker_cache[oldest].path);
                    free(g_marker_cache[oldest].marker);
                    slot = &g_marker_cache[oldest];
                    memset(slot, 0, sizeof(*slot));
                    slot->path = dup_str(path);
                } else {
                    MarkerCacheEntry *grown = (MarkerCacheEntry *)realloc(
                        g_marker_cache, (g_marker_count + 1) * sizeof(MarkerCacheEntry));
                    if (grown) {
                        g_marker_cache = grown;
                        slot = &g_marker_cache[g_marker_count++];
                        memset(slot, 0, sizeof(*slot));
                        slot->path = dup_str(path);
                    }
                }
            }
            if (slot && slot->path) {
                slot->st = st;
                slot->before = before;
                memcpy(slot->checkpoint, sum, 32);
                free(slot->marker);
                slot->marker = found ? dup_strn(found, found_len) : NULL;
                slot->marker_len = found ? found_len : 0;
                slot->marker_end = found_end;
                slot->used_ms = monotonic_ms();
            }
            pthread_mutex_unlock(&g_marker_mu);
        }
    }

    *out_len = found_len;
    return found;
}

/* ============================================================================
 * Rollout activity & tail status cache (agents.go + threads.go parity)
 * ============================================================================ */

char *rollout_activity_line(const char *line, size_t len) {
    if (!line || len == 0) {
        return NULL;
    }
    yyjson_doc *doc = yyjson_read(line, len, 0);
    if (!doc) {
        return NULL;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return NULL;
    }
    const char *rtype = val_str(root, "type");
    yyjson_val *payload = yyjson_obj_get(root, "payload");
    char *out = NULL;
    if (payload && yyjson_is_obj(payload)) {
        if (strcmp(rtype, "event_msg") == 0 &&
            strcmp(val_str(payload, "type"), "item_completed") == 0) {
            yyjson_val *item = yyjson_obj_get(payload, "item");
            const char *it = val_str(item, "type");
            if (strcmp(it, "AgentMessage") == 0) {
                char *txt = join_texts_val(yyjson_obj_get(item, "content"), "text");
                if (txt && txt[0] != '\0') {
                    out = clip_plain(txt, 160);
                }
                free(txt);
            } else if (strcmp(it, "Reasoning") == 0) {
                char *txt = join_texts_val(yyjson_obj_get(item, "summary_text"), "text");
                if (txt && txt[0] != '\0') {
                    out = clip_plain(txt, 160);
                }
                free(txt);
            } else if (strcmp(it, "CommandExecution") == 0) {
                out = dup_str("Running A Command");
            } else if (strcmp(it, "FileChange") == 0) {
                out = dup_str("Updating Files");
            }
        } else if (strcmp(rtype, "response_item") == 0) {
            const char *pt = val_str(payload, "type");
            if (strcmp(pt, "function_call") == 0 || strcmp(pt, "custom_tool_call") == 0) {
                char *clipped = clip_plain(val_str(payload, "name"), 100);
                if (clipped) {
                    StrBuf b;
                    strbuf_init(&b);
                    strbuf_append_str(&b, "Using ");
                    strbuf_append_str(&b, clipped);
                    free(clipped);
                    out = b.data;
                }
            } else if (strcmp(pt, "reasoning") == 0) {
                char *txt = join_texts_val(yyjson_obj_get(payload, "summary"), "text");
                if (txt && txt[0] != '\0') {
                    out = clip_plain(txt, 160);
                }
                free(txt);
            }
        }
    }
    yyjson_doc_free(doc);
    return out;
}

typedef struct StatusCacheEntry {
    char *path;
    struct stat st;
    bool running;
    char *last_msg;
    char *last_err;
    int64_t turn_at;
    char *activity;
    uint64_t used_ms;
} StatusCacheEntry;

static pthread_mutex_t g_status_mu = PTHREAD_MUTEX_INITIALIZER;
static StatusCacheEntry *g_status_cache = NULL;
static size_t g_status_count = 0;

bool rollout_status_cache_changed(const char *path, const struct stat *st) {
    if (!path || !st) {
        return false;
    }
    pthread_mutex_lock(&g_status_mu);
    bool changed = true;
    for (size_t i = 0; i < g_status_count; i++) {
        if (strcmp(g_status_cache[i].path, path) == 0) {
            changed = !same_stat_file(&g_status_cache[i].st, st);
            break;
        }
    }
    pthread_mutex_unlock(&g_status_mu);
    return changed;
}

static bool inspect_tail_status_line(const char *line, size_t len, RolloutStatus *rs) {
    if (!line || len == 0) {
        return false;
    }
    if (!rs->activity) {
        rs->activity = rollout_activity_line(line, len);
    }
    if (memmem(line, len, "\"event_msg\"", 11) == NULL) {
        return false;
    }
    int kind = 0;
    if (memmem(line, len, "\"type\":\"task_started\"", 21) != NULL) {
        kind = 1;
    } else if (memmem(line, len, "\"type\":\"task_complete\"", 22) != NULL) {
        kind = 2;
    } else if (memmem(line, len, "\"type\":\"turn_aborted\"", 21) != NULL) {
        kind = 3;
    } else {
        return false;
    }

    yyjson_doc *doc = yyjson_read(line, len, 0);
    if (!doc) {
        rs->running = (kind == 1);
        if (kind == 3) {
            rs->last_err = dup_str("Stopped");
        }
        return true;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *pl = (root && yyjson_is_obj(root)) ? yyjson_obj_get(root, "payload") : NULL;
    rs->running = (kind == 1);
    if (pl && yyjson_is_obj(pl)) {
        const char *lam = val_str(pl, "last_agent_message");
        if (lam[0] != '\0') {
            rs->last_msg = clip_plain(lam, 300);
        }
        int64_t started = 0;
        if (val_i64(pl, "started_at", &started)) {
            rs->turn_at = started * 1000;
        }
        yyjson_val *err_obj = yyjson_obj_get(pl, "error");
        if (err_obj && yyjson_is_obj(err_obj)) {
            char *et = error_text(val_str(err_obj, "message"));
            if (et) {
                rs->last_err = clip_plain(et, 300);
                free(et);
            }
        } else if (kind == 3) {
            rs->last_err = dup_str("Stopped");
        }
    } else if (kind == 3) {
        rs->last_err = dup_str("Stopped");
    }
    yyjson_doc_free(doc);
    return true;
}

bool rollout_tail_status(const char *path,
                            const struct stat *st,
                            RolloutStatus *out_status) {
    memset(out_status, 0, sizeof(*out_status));
    if (!path || !st) {
        return false;
    }

    pthread_mutex_lock(&g_status_mu);
    for (size_t i = 0; i < g_status_count; i++) {
        StatusCacheEntry *c = &g_status_cache[i];
        if (strcmp(c->path, path) == 0 && same_stat_file(&c->st, st)) {
            c->used_ms = monotonic_ms();
            out_status->running = c->running;
            out_status->last_msg = dup_nonempty(c->last_msg);
            out_status->last_err = dup_nonempty(c->last_err);
            out_status->turn_at = c->turn_at;
            out_status->activity = dup_nonempty(c->activity);
            pthread_mutex_unlock(&g_status_mu);
            return true;
        }
    }
    pthread_mutex_unlock(&g_status_mu);

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }

    int64_t start = st->st_size - (int64_t)TAIL_STATUS_BYTES;
    if (start < 0) {
        start = 0;
    }
    size_t want = (size_t)(st->st_size - start);
    char *buf = (want > 0) ? (char *)malloc(want + 1) : NULL;
    if (want > 0 && buf) {
        ssize_t n = pread(fd, buf, want, (off_t)start);
        if (n > 0) {
            size_t len = (size_t)n;
            buf[len] = '\0';
            /* Find end of first partial line if start > 0 */
            size_t min_pos = 0;
            if (start > 0) {
                char *fnl = (char *)memchr(buf, '\n', len);
                min_pos = fnl ? (size_t)(fnl - buf) + 1 : len;
            }
            bool matched = false;
            size_t pos = len;
            while (pos > min_pos) {
                size_t line_end = pos;
                if (line_end > min_pos && buf[line_end - 1] == '\n') {
                    line_end--;
                }
                size_t line_start = line_end;
                while (line_start > min_pos && buf[line_start - 1] != '\n') {
                    line_start--;
                }
                size_t llen = line_end - line_start;
                if (llen > 0 && inspect_tail_status_line(buf + line_start, llen, out_status)) {
                    matched = true;
                    break;
                }
                if (line_start == min_pos) {
                    break;
                }
                pos = line_start - 1;
            }
            if (!matched && start > 0) {
                size_t mlen = 0;
                char *marker = previous_turn_marker(fd, path, start, &mlen);
                if (marker) {
                    (void)inspect_tail_status_line(marker, mlen, out_status);
                    free(marker);
                }
            }
        }
    }
    free(buf);
    close(fd);

    pthread_mutex_lock(&g_status_mu);
    StatusCacheEntry *slot = NULL;
    for (size_t i = 0; i < g_status_count; i++) {
        if (strcmp(g_status_cache[i].path, path) == 0) {
            slot = &g_status_cache[i];
            break;
        }
    }
    if (!slot) {
        if (g_status_count >= STATUS_CACHE_CAP) {
            size_t oldest = 0;
            for (size_t i = 1; i < g_status_count; i++) {
                if (g_status_cache[i].used_ms < g_status_cache[oldest].used_ms) {
                    oldest = i;
                }
            }
            slot = &g_status_cache[oldest];
            free(slot->path);
            free(slot->last_msg);
            free(slot->last_err);
            free(slot->activity);
            memset(slot, 0, sizeof(*slot));
            slot->path = dup_str(path);
        } else {
            StatusCacheEntry *grown = (StatusCacheEntry *)realloc(
                g_status_cache, (g_status_count + 1) * sizeof(StatusCacheEntry));
            if (grown) {
                g_status_cache = grown;
                slot = &g_status_cache[g_status_count++];
                memset(slot, 0, sizeof(*slot));
                slot->path = dup_str(path);
            }
        }
    }
    if (slot && slot->path) {
        slot->st = *st;
        slot->running = out_status->running;
        free(slot->last_msg);
        slot->last_msg = dup_nonempty(out_status->last_msg);
        free(slot->last_err);
        slot->last_err = dup_nonempty(out_status->last_err);
        slot->turn_at = out_status->turn_at;
        free(slot->activity);
        slot->activity = dup_nonempty(out_status->activity);
        slot->used_ms = monotonic_ms();
    }
    pthread_mutex_unlock(&g_status_mu);
    return true;
}

bool rollout_find_by_id(const char *codex_home,
                           const char *thread_id,
                           char *out_path,
                           size_t cap) {
    if (!codex_home || !thread_id || thread_id[0] == '\0' || !out_path || cap == 0) {
        return false;
    }
    out_path[0] = '\0';
    /* Validate thread_id has no path separators or glob metacharacters */
    for (const char *p = thread_id; *p != '\0'; p++) {
        if (*p == '/' || *p == '\\' || *p == '*' || *p == '?' || *p == '[') {
            return false;
        }
    }
    char pattern[768];
    int pn = snprintf(pattern, sizeof(pattern), "%s/sessions/*/*/*/rollout-*-%s.jsonl",
                      codex_home, thread_id);
    if (pn < 0 || (size_t)pn >= sizeof(pattern)) {
        return false;
    }
#ifdef _WIN32
    char sess_dir[PATH_MAX];
    int sn = snprintf(sess_dir, sizeof(sess_dir), "%s/sessions", codex_home);
    if (sn <= 0 || (size_t)sn >= sizeof(sess_dir)) {
        return false;
    }
    char suffix[256];
    int sufn = snprintf(suffix, sizeof(suffix), "-%s.jsonl", thread_id);
    if (sufn <= 0 || (size_t)sufn >= sizeof(suffix)) {
        return false;
    }
    size_t suf_len = (size_t)sufn;
    char best[PATH_MAX];
    best[0] = '\0';

    DIR *dy = opendir(sess_dir);
    if (!dy) {
        return false;
    }
    struct dirent *ey;
    while ((ey = readdir(dy)) != NULL) {
        if (ey->d_name[0] == '.') continue;
        char ydir[PATH_MAX];
        if (snprintf(ydir, sizeof(ydir), "%s/%s", sess_dir, ey->d_name) >= (int)sizeof(ydir)) continue;
        DIR *dm = opendir(ydir);
        if (!dm) continue;
        struct dirent *em;
        while ((em = readdir(dm)) != NULL) {
            if (em->d_name[0] == '.') continue;
            char mdir[PATH_MAX];
            if (snprintf(mdir, sizeof(mdir), "%s/%s", ydir, em->d_name) >= (int)sizeof(mdir)) continue;
            DIR *dd = opendir(mdir);
            if (!dd) continue;
            struct dirent *ed;
            while ((ed = readdir(dd)) != NULL) {
                if (ed->d_name[0] == '.') continue;
                char ddir[PATH_MAX];
                if (snprintf(ddir, sizeof(ddir), "%s/%s", mdir, ed->d_name) >= (int)sizeof(ddir)) continue;
                DIR *df = opendir(ddir);
                if (!df) continue;
                struct dirent *ef;
                while ((ef = readdir(df)) != NULL) {
                    const char *fn = ef->d_name;
                    size_t fnlen = strlen(fn);
                    if (fnlen <= 8u + suf_len || strncmp(fn, "rollout-", 8u) != 0) continue;
                    if (memcmp(fn + fnlen - suf_len, suffix, suf_len) != 0) continue;
                    char cand[PATH_MAX];
                    if (snprintf(cand, sizeof(cand), "%s/%s", ddir, fn) >= (int)sizeof(cand)) continue;
                    if (best[0] == '\0' || strcmp(cand, best) > 0) {
                        snprintf(best, sizeof(best), "%s", cand);
                    }
                }
                closedir(df);
            }
            closedir(dd);
        }
        closedir(dm);
    }
    closedir(dy);
    if (best[0] == '\0') {
        return false;
    }
    snprintf(out_path, cap, "%s", best);
    return true;
#else
    glob_t g;
    memset(&g, 0, sizeof(g));
    if (glob(pattern, 0, NULL, &g) != 0 || g.gl_pathc == 0) {
        globfree(&g);
        return false;
    }
    snprintf(out_path, cap, "%s", g.gl_pathv[g.gl_pathc - 1]);
    globfree(&g);
    return true;
#endif
}

void rollout_caches_clear(void) {
    pthread_mutex_lock(&g_status_mu);
    for (size_t i = 0; i < g_status_count; i++) {
        free(g_status_cache[i].path);
        free(g_status_cache[i].last_msg);
        free(g_status_cache[i].last_err);
        free(g_status_cache[i].activity);
    }
    free(g_status_cache);
    g_status_cache = NULL;
    g_status_count = 0;
    pthread_mutex_unlock(&g_status_mu);

    pthread_mutex_lock(&g_marker_mu);
    for (size_t i = 0; i < g_marker_count; i++) {
        free(g_marker_cache[i].path);
        free(g_marker_cache[i].marker);
    }
    free(g_marker_cache);
    g_marker_cache = NULL;
    g_marker_count = 0;
    pthread_mutex_unlock(&g_marker_mu);
}

/* ============================================================================
 * RolloutView (rollout.go parity)
 * ============================================================================ */

typedef struct RolloutTurnSlot {
    Turn turn;
    StrBuf diff_buf;
} RolloutTurnSlot;

struct RolloutView {
    char *path;
    char *home_dir;
    int64_t tail_bytes;
    size_t max_turns;
    int64_t offset;
    bool clipped;
    RolloutTurnSlot **turns;
    size_t turn_count;
    size_t turn_cap;
    RolloutTurnSlot *cur;
    int64_t ctx_used;
    int64_t ctx_max;
};

static void rollout_view_clear_turns(RolloutView *v) {
    for (size_t i = 0; i < v->turn_count; i++) {
        rollout_turn_free(&v->turns[i]->turn);
        strbuf_free(&v->turns[i]->diff_buf);
        free(v->turns[i]);
    }
    free(v->turns);
    v->turns = NULL;
    v->turn_count = 0;
    v->turn_cap = 0;
    v->cur = NULL;
    v->clipped = false;
}

RolloutView *rollout_create(const char *path, const char *home_dir) {
    RolloutView *v = (RolloutView *)calloc(1, sizeof(RolloutView));
    if (!v) {
        return NULL;
    }
    v->path = dup_str(path ? path : "");
    v->home_dir = dup_str(home_dir ? home_dir : "");
    v->tail_bytes = TAIL_BYTES;
    v->max_turns = 40;
    return v;
}

void rollout_destroy(RolloutView *v) {
    if (!v) {
        return;
    }
    rollout_view_clear_turns(v);
    free(v->path);
    free(v->home_dir);
    free(v);
}

static bool change_add_size(size_t **arr, size_t *count, size_t val) {
    for (size_t i = 0; i < *count; i++) {
        if ((*arr)[i] == val) {
            return true;
        }
    }
    size_t *grown = (size_t *)realloc(*arr, (*count + 1) * sizeof(size_t));
    if (!grown) {
        return false;
    }
    *arr = grown;
    (*arr)[(*count)++] = val;
    return true;
}

static bool change_add_item(RolloutChange *ch, size_t turn_idx, size_t item_idx) {
    if (!ch) {
        return true;
    }
    RolloutItemDelta *grown = (RolloutItemDelta *)realloc(
        ch->item_deltas, (ch->item_delta_count + 1) * sizeof(RolloutItemDelta));
    if (!grown) {
        return false;
    }
    ch->item_deltas = grown;
    ch->item_deltas[ch->item_delta_count].turn_idx = turn_idx;
    ch->item_deltas[ch->item_delta_count].item_idx = item_idx;
    ch->item_delta_count++;
    return true;
}

static void change_shift_down(RolloutChange *ch) {
    if (!ch) {
        return;
    }
    size_t nw = 0;
    for (size_t i = 0; i < ch->new_turn_count; i++) {
        if (ch->new_turns[i] > 0) {
            ch->new_turns[nw++] = ch->new_turns[i] - 1;
        }
    }
    ch->new_turn_count = nw;

    size_t sw = 0;
    for (size_t i = 0; i < ch->status_turn_count; i++) {
        if (ch->status_turns[i] > 0) {
            ch->status_turns[sw++] = ch->status_turns[i] - 1;
        }
    }
    ch->status_turn_count = sw;

    size_t iw = 0;
    for (size_t i = 0; i < ch->item_delta_count; i++) {
        if (ch->item_deltas[i].turn_idx > 0) {
            ch->item_deltas[iw].turn_idx = ch->item_deltas[i].turn_idx - 1;
            ch->item_deltas[iw].item_idx = ch->item_deltas[i].item_idx;
            iw++;
        }
    }
    ch->item_delta_count = iw;
}

static RolloutTurnSlot *rollout_turn_for(RolloutView *v,
                                           const char *id,
                                           RolloutChange *ch,
                                           size_t *out_idx) {
    const char *use_id = id;
    if (!use_id || use_id[0] == '\0') {
        if (v->cur) {
            for (size_t i = 0; i < v->turn_count; i++) {
                if (v->turns[i] == v->cur) {
                    *out_idx = i;
                    return v->cur;
                }
            }
        }
        use_id = "earlier";
    }
    for (size_t i = 0; i < v->turn_count; i++) {
        if (v->turns[i]->turn.key && strcmp(v->turns[i]->turn.key, use_id) == 0) {
            *out_idx = i;
            return v->turns[i];
        }
    }
    RolloutTurnSlot *slot = (RolloutTurnSlot *)calloc(1, sizeof(RolloutTurnSlot));
    if (!slot) {
        return NULL;
    }
    slot->turn.key = dup_str(use_id);
    slot->turn.turn_id = dup_str(use_id);
    strbuf_init(&slot->diff_buf);

    if (v->turn_count == v->turn_cap) {
        size_t ncap = v->turn_cap ? v->turn_cap * 2 : 32;
        RolloutTurnSlot **grown = (RolloutTurnSlot **)realloc(
            v->turns, ncap * sizeof(RolloutTurnSlot *));
        if (!grown) {
            rollout_turn_free(&slot->turn);
            strbuf_free(&slot->diff_buf);
            free(slot);
            return NULL;
        }
        v->turns = grown;
        v->turn_cap = ncap;
    }
    v->turns[v->turn_count++] = slot;

    if (v->turn_count > v->max_turns) {
        RolloutTurnSlot *old = v->turns[0];
        if (v->cur == old) {
            v->cur = NULL;
        }
        rollout_turn_free(&old->turn);
        strbuf_free(&old->diff_buf);
        free(old);
        memmove(&v->turns[0], &v->turns[1], (v->turn_count - 1) * sizeof(RolloutTurnSlot *));
        v->turn_count--;
        v->clipped = true;
        change_shift_down(ch);
    }

    size_t idx = v->turn_count - 1;
    if (ch) {
        (void)change_add_size(&ch->new_turns, &ch->new_turn_count, idx);
    }
    *out_idx = idx;
    return slot;
}

static bool turn_append_item(Turn *t, const TurnItem *it) {
    if (t->item_count == t->item_cap) {
        size_t ncap = t->item_cap ? t->item_cap * 2 : 8;
        TurnItem *grown = (TurnItem *)realloc(t->items, ncap * sizeof(TurnItem));
        if (!grown) {
            return false;
        }
        t->items = grown;
        t->item_cap = ncap;
    }
    t->items[t->item_count++] = *it;
    return true;
}

static void rollout_apply_line(RolloutView *v, const char *line, size_t len, RolloutChange *ch) {
    while (len > 0 && isspace((unsigned char)line[0])) {
        line++;
        len--;
    }
    while (len > 0 && isspace((unsigned char)line[len - 1])) {
        len--;
    }
    if (len == 0) {
        return;
    }

    yyjson_doc *doc = yyjson_read(line, len, 0);
    if (!doc) {
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    const char *ltype = val_str(root, "type");
    if (strcmp(ltype, "event_msg") == 0) {
        yyjson_val *p = yyjson_obj_get(root, "payload");
        if (!p || !yyjson_is_obj(p)) {
            yyjson_doc_free(doc);
            return;
        }
        const char *ptype = val_str(p, "type");
        if (strcmp(ptype, "task_started") == 0) {
            size_t tidx = 0;
            RolloutTurnSlot *slot = rollout_turn_for(v, val_str(p, "turn_id"), ch, &tidx);
            if (slot) {
                free(slot->turn.status);
                slot->turn.status = dup_str("inProgress");
                int64_t s = 0;
                if (val_i64(p, "started_at", &s)) {
                    slot->turn.started_at = s * 1000;
                }
                int64_t w = 0;
                if (val_i64(p, "model_context_window", &w)) {
                    v->ctx_max = w;
                }
                v->cur = slot;
                if (ch) {
                    (void)change_add_size(&ch->status_turns, &ch->status_turn_count, tidx);
                }
            }
        } else if (strcmp(ptype, "task_complete") == 0) {
            size_t tidx = 0;
            RolloutTurnSlot *slot = rollout_turn_for(v, val_str(p, "turn_id"), ch, &tidx);
            if (slot) {
                free(slot->turn.status);
                slot->turn.status = dup_str("completed");
                (void)val_i64(p, "duration_ms", &slot->turn.duration_ms);
                yyjson_val *err_obj = yyjson_obj_get(p, "error");
                if (err_obj && yyjson_is_obj(err_obj)) {
                    free(slot->turn.status);
                    slot->turn.status = dup_str("failed");
                    free(slot->turn.error);
                    slot->turn.error = error_text(val_str(err_obj, "message"));
                }
                if (ch) {
                    (void)change_add_size(&ch->status_turns, &ch->status_turn_count, tidx);
                }
            }
        } else if (strcmp(ptype, "turn_aborted") == 0) {
            size_t tidx = 0;
            RolloutTurnSlot *slot = rollout_turn_for(v, val_str(p, "turn_id"), ch, &tidx);
            if (slot) {
                free(slot->turn.status);
                slot->turn.status = dup_str("interrupted");
                if (ch) {
                    (void)change_add_size(&ch->status_turns, &ch->status_turn_count, tidx);
                }
            }
        } else if (strcmp(ptype, "token_count") == 0) {
            yyjson_val *info = yyjson_obj_get(p, "info");
            if (info && yyjson_is_obj(info)) {
                yyjson_val *last = yyjson_obj_get(info, "last_token_usage");
                int64_t inp = 0;
                if (val_i64(last, "input_tokens", &inp)) {
                    v->ctx_used = inp;
                    if (ch) {
                        ch->ctx_changed = true;
                    }
                }
                int64_t w = 0;
                if (val_i64(info, "model_context_window", &w)) {
                    v->ctx_max = w;
                }
            }
        } else if (strcmp(ptype, "item_completed") == 0) {
            yyjson_val *im = yyjson_obj_get(p, "item");
            TurnItem it;
            if (rollout_item_from_val(im, v->home_dir, &it)) {
                size_t tidx = 0;
                RolloutTurnSlot *slot = rollout_turn_for(v, val_str(p, "turn_id"), ch, &tidx);
                if (slot && turn_append_item(&slot->turn, &it)) {
                    size_t iidx = slot->turn.item_count - 1;
                    (void)change_add_item(ch, tidx, iidx);
                    if (slot->turn.items[iidx].k && strcmp(slot->turn.items[iidx].k, "file") == 0) {
                        slot->turn.has_diff = true;
                        if (slot->diff_buf.len < MAX_TURN_DIFF) {
                            char *diff_s = rollout_diff_from_val(im);
                            if (diff_s) {
                                strbuf_append_str(&slot->diff_buf, diff_s);
                                free(diff_s);
                            }
                        }
                    }
                } else {
                    turn_item_free(&it);
                }
            }
        }
    } else if (strcmp(ltype, "compacted") == 0) {
        if (v->cur) {
            size_t tidx = 0;
            bool found = false;
            for (size_t i = 0; i < v->turn_count; i++) {
                if (v->turns[i] == v->cur) {
                    tidx = i;
                    found = true;
                    break;
                }
            }
            if (found) {
                TurnItem it;
                memset(&it, 0, sizeof(it));
                it.id = dup_str("compact");
                it.k = dup_str("info");
                it.text = dup_str("Context compacted");
                if (turn_append_item(&v->cur->turn, &it)) {
                    (void)change_add_item(ch, tidx, v->cur->turn.item_count - 1);
                } else {
                    turn_item_free(&it);
                }
            }
        }
    }

    yyjson_doc_free(doc);
}

static RelayStatus rollout_consume_fd(RolloutView *v, int fd, bool skip_first, RolloutChange *ch) {
    static const size_t k_chunk = 256u * 1024u;
    char *rbuf = (char *)malloc(k_chunk);
    if (!rbuf) {
        return STATUS_ERR_NOMEM;
    }

    StrBuf line_buf;
    strbuf_init(&line_buf);
    bool first = true;
    bool skip_oversized = false;
    size_t skipped_bytes = 0;

    for (;;) {
        ssize_t n = read(fd, rbuf, k_chunk);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            free(rbuf);
            strbuf_free(&line_buf);
            return STATUS_ERR_IO;
        }
        if (n == 0) {
            break;
        }

        size_t pos = 0;
        size_t total = (size_t)n;
        while (pos < total) {
            char *nl = (char *)memchr(rbuf + pos, '\n', total - pos);
            if (!nl) {
                size_t rem = total - pos;
                if (skip_oversized) {
                    skipped_bytes += rem;
                } else if (line_buf.len + rem > MAX_JSONL_LINE) {
                    skip_oversized = true;
                    skipped_bytes = line_buf.len + rem;
                    line_buf.len = 0;
                } else {
                    (void)strbuf_append(&line_buf, rbuf + pos, rem);
                }
                break;
            }

            size_t seg_len = (size_t)(nl - (rbuf + pos));
            if (skip_oversized) {
                v->offset += (int64_t)(skipped_bytes + seg_len + 1);
                skip_oversized = false;
                skipped_bytes = 0;
                line_buf.len = 0;
                first = false;
                pos += seg_len + 1;
                continue;
            }

            size_t full_line_bytes = line_buf.len + seg_len + 1;
            v->offset += (int64_t)full_line_bytes;

            if (first && skip_first) {
                first = false;
                line_buf.len = 0;
                pos += seg_len + 1;
                continue;
            }
            first = false;

            if (line_buf.len == 0) {
                rollout_apply_line(v, rbuf + pos, seg_len, ch);
            } else {
                if (line_buf.len + seg_len <= MAX_JSONL_LINE &&
                    strbuf_append(&line_buf, rbuf + pos, seg_len)) {
                    rollout_apply_line(v, line_buf.data, line_buf.len, ch);
                }
                line_buf.len = 0;
            }
            pos += seg_len + 1;
        }
    }

    /* Partial trailing line without newline is intentionally not consumed yet,
       so v->offset stops right after the last '\n'. */
    free(rbuf);
    strbuf_free(&line_buf);
    return STATUS_OK;
}

RelayStatus rollout_load(RolloutView *v) {
    if (!v || !v->path || v->path[0] == '\0') {
        return STATUS_ERR_INVALID;
    }
    rollout_view_clear_turns(v);

    int fd = open(v->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return STATUS_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return STATUS_ERR_IO;
    }

    int64_t start = st.st_size - v->tail_bytes;
    bool skip_first = start > 0;
    if (start < 0) {
        start = 0;
    }
    v->clipped = skip_first;
    if (lseek(fd, (off_t)start, SEEK_SET) < 0) {
        close(fd);
        return STATUS_ERR_IO;
    }
    v->offset = start;

    if (skip_first) {
        size_t mlen = 0;
        char *marker = previous_turn_marker(fd, v->path, start, &mlen);
        if (marker) {
            yyjson_doc *mdoc = yyjson_read(marker, mlen, 0);
            if (mdoc) {
                yyjson_val *mroot = yyjson_doc_get_root(mdoc);
                yyjson_val *mpl = (mroot && yyjson_is_obj(mroot)) ? yyjson_obj_get(mroot, "payload") : NULL;
                if (strcmp(val_str(mpl, "type"), "task_started") == 0) {
                    rollout_apply_line(v, marker, mlen, NULL);
                }
                yyjson_doc_free(mdoc);
            }
            free(marker);
            /* Restore fd position after pread (pread doesn't move offset, safe either way) */
            (void)lseek(fd, (off_t)start, SEEK_SET);
        }
    }

    RelayStatus rc = rollout_consume_fd(v, fd, skip_first, NULL);
    close(fd);
    return rc;
}

bool rollout_grow(RolloutView *v, size_t want_turns) {
    if (!v) {
        return false;
    }
    if (want_turns + 10 > v->max_turns) {
        v->max_turns = want_turns + 10;
    }
    if (v->turn_count >= want_turns || !v->clipped || v->tail_bytes >= MAX_TAIL_BYTES) {
        return v->turn_count >= want_turns;
    }
    while (v->turn_count < want_turns && v->clipped && v->tail_bytes < MAX_TAIL_BYTES) {
        v->tail_bytes *= 4;
        if (v->tail_bytes > MAX_TAIL_BYTES) {
            v->tail_bytes = MAX_TAIL_BYTES;
        }
        (void)rollout_load(v);
    }
    return true;
}

bool rollout_has_older(const RolloutView *v, size_t window) {
    if (!v) {
        return false;
    }
    return v->turn_count > window || (v->clipped && v->tail_bytes < MAX_TAIL_BYTES);
}

RelayStatus rollout_poll(RolloutView *v, RolloutChange *out_ch) {
    memset(out_ch, 0, sizeof(*out_ch));
    if (!v || !v->path || v->path[0] == '\0') {
        return STATUS_ERR_INVALID;
    }
    int fd = open(v->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return STATUS_ERR_IO;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return STATUS_ERR_IO;
    }
    if (st.st_size <= v->offset) {
        close(fd);
        return STATUS_OK;
    }
    if (lseek(fd, (off_t)v->offset, SEEK_SET) < 0) {
        close(fd);
        return STATUS_ERR_IO;
    }
    RelayStatus rc = rollout_consume_fd(v, fd, false, out_ch);
    close(fd);
    return rc;
}

size_t rollout_turn_count(const RolloutView *v) {
    return v ? v->turn_count : 0;
}

const Turn *rollout_turn_at(const RolloutView *v, size_t idx) {
    if (!v || idx >= v->turn_count) {
        return NULL;
    }
    return &v->turns[idx]->turn;
}

const Turn *rollout_last_turn(const RolloutView *v) {
    if (!v || v->turn_count == 0) {
        return NULL;
    }
    return &v->turns[v->turn_count - 1]->turn;
}

bool rollout_running(const RolloutView *v) {
    const Turn *last = rollout_last_turn(v);
    return last && last->status && strcmp(last->status, "inProgress") == 0;
}

int64_t rollout_ctx_used(const RolloutView *v) {
    return v ? v->ctx_used : 0;
}

int64_t rollout_ctx_max(const RolloutView *v) {
    return v ? v->ctx_max : 0;
}

const char *rollout_diff(const RolloutView *v, const char *key) {
    if (!v || !key) {
        return "";
    }
    for (size_t i = 0; i < v->turn_count; i++) {
        if (v->turns[i]->turn.key && strcmp(v->turns[i]->turn.key, key) == 0) {
            return v->turns[i]->diff_buf.data ? v->turns[i]->diff_buf.data : "";
        }
    }
    return "";
}

yyjson_mut_val *rollout_snapshot_to_yyjson(const RolloutView *v,
                                              yyjson_mut_doc *doc,
                                              size_t max_turns,
                                              bool mark_last_interrupted) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    if (!arr || !v) {
        return arr;
    }
    size_t start = 0;
    if (v->turn_count > max_turns) {
        start = v->turn_count - max_turns;
    }
    for (size_t i = start; i < v->turn_count; i++) {
        Turn tmp = v->turns[i]->turn;
        char interrupted_lit[] = "interrupted";
        if (mark_last_interrupted && i + 1 == v->turn_count) {
            tmp.status = interrupted_lit;
        }
        yyjson_mut_val *tv = rollout_turn_to_yyjson(doc, &tmp);
        if (tv) {
            yyjson_mut_arr_append(arr, tv);
        }
    }
    return arr;
}

/* Public helper declared in include/types.h for core unit tests and tooling. */
char *rollout_parse_file_json(const char *path, int window_turns, size_t *out_len) {
    if (out_len) {
        *out_len = 0;
    }
    if (!path || path[0] == '\0') {
        return NULL;
    }
    size_t win = (window_turns > 0) ? (size_t)window_turns : 15u;
#ifdef _WIN32
    const char *home = getenv("USERPROFILE");
    if (!home || home[0] == '\0') home = getenv("HOME");
#else
    const char *home = getenv("HOME");
#endif
    RolloutView *v = rollout_create(path, home ? home : "");
    if (!v) {
        return NULL;
    }
    if (win > v->max_turns) {
        v->max_turns = win + 10;
    }
    if (rollout_load(v) != STATUS_OK) {
        rollout_destroy(v);
        return NULL;
    }
    if (win > 15) {
        (void)rollout_grow(v, win);
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        rollout_destroy(v);
        return NULL;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *turns = rollout_snapshot_to_yyjson(v, doc, win, false);
    yyjson_mut_obj_add_val(doc, root, "turns", turns);
    yyjson_mut_obj_add_bool(doc, root, "hasOlder", rollout_has_older(v, win));
    yyjson_mut_obj_add_bool(doc, root, "running", rollout_running(v));
    yyjson_mut_obj_add_sint(doc, root, "ctxUsed", rollout_ctx_used(v));
    yyjson_mut_obj_add_sint(doc, root, "ctxMax", rollout_ctx_max(v));

    char *json = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    rollout_destroy(v);
    return json;
}
