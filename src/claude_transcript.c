#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include "types.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include <openssl/evp.h>

/* --- Constants (match convert.go / images.go / audio.go) --- */

#define CT_MAX_OUTPUT 1500u
#define CT_MAX_DIFF 4000u
#define CT_MAX_ARGS 600u
#define CT_MAX_LINE_BYTES (192u * 1024u * 1024u)
#define CT_MAX_IMAGE_BYTES (25u * 1024u * 1024u)
#define CT_MAX_AUDIO_BYTES (128u * 1024u * 1024u)
#define CT_MAX_ATTACH 12u

/* --- Shared internal types (also declared in claude.c) --- */

typedef struct CtQuestion {
    char *id;
    char *header;
    char *question;
    char **options;
    size_t option_count;
    char **descriptions;
    size_t desc_count;
    bool other;
    bool secret;
    bool multi_select;
    bool free_text;
} CtQuestion;

typedef struct CtCommand {
    char *name;
    char *description;
    char *input_hint;
} CtCommand;

typedef struct CtRequestOption {
    char *id;
    char *label;
    char *kind;
} CtRequestOption;

typedef struct CtRequest {
    char *id;
    char *method;
    char *kind;
    char *title;
    char *body;
    CtRequestOption *options;
    size_t option_count;
    CtQuestion *questions;
    size_t question_count;
} CtRequest;

typedef struct CtMeta {
    char *provider;
    char *permission_mode;
    char *title;
    char *cwd;
    char *branch;
    char *model;
    char *effort;
    int64_t ctx_used;
    int64_t ctx_max;
    int64_t turn_at;
    bool has_older;
    char *mode;
    bool running;
    bool read_only;
    char *agent_state;
    CtRequest *requests;
    size_t request_count;
    CtCommand *commands;
    size_t command_count;
} CtMeta;

typedef struct CtItem {
    char *id;
    char *k;
    char *text;
    char *title;
    char *body;
    char *status;
    bool has_exit;
    int exit_code;
    char *phase;
    char **images;
    size_t image_count;
    char **audio;
    size_t audio_count;
    char *agent_path;
    char *agent_id;
    char *agent_kind;
} CtItem;

typedef struct CtTurn {
    char *key;
    char *turn_id;
    char *status;
    int64_t started_at;
    int64_t duration_ms;
    char *error;
    bool has_diff;
    CtItem *items;
    size_t item_count;
    size_t item_cap;
} CtTurn;

typedef struct CtDiff {
    char *key;
    char *text;
} CtDiff;

typedef struct CtToolPos {
    char *tool_id;
    size_t turn_idx;
    size_t item_idx;
} CtToolPos;

typedef struct CtTranscript {
    CtMeta meta;
    CtTurn *turns;
    size_t turn_count;
    size_t turn_cap;
    char *first;
    char *parent_id;
    bool more;
    CtDiff *diffs;
    size_t diff_count;
    size_t diff_cap;
    int cur;
    CtToolPos *tools;
    size_t tool_count;
    size_t tool_cap;
    bool agent;
    char *origin;
} CtTranscript;

typedef struct CtWorkRef {
    char *id;
    char *tool_id;
    char *title;
    char *kind;
    char *state;
    char *output;
    char *directory;
    int64_t at;
} CtWorkRef;

typedef struct CtWorkSummary {
    char *activity;
    char *model;
    bool finished;
} CtWorkSummary;

typedef struct CtWorkIndex {
    dev_t dev;
    ino_t ino;
    int64_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    int64_t offset;
    uint8_t checkpoint[32];
    bool has_file;
    CtWorkRef *refs;
    size_t ref_count;
    size_t ref_cap;
    CtWorkRef *tools;
    size_t tool_count;
    size_t tool_cap;
} CtWorkIndex;

/* --- Forward declarations for internal callers --- */

CtTranscript *ct_new(void);
void ct_free(CtTranscript *tr);
void ct_meta_free(CtMeta *m);
void ct_meta_copy(CtMeta *dst, const CtMeta *src);
void ct_meta_merge_commands(CtMeta *m, yyjson_val *arr);
void ct_item_free(CtItem *it);
void ct_item_copy(CtItem *dst, const CtItem *src);
void ct_turn_free(CtTurn *t);
void ct_turn_copy(CtTurn *dst, const CtTurn *src);
char *ct_clip_plain(const char *s, size_t n);
char *ct_clip_head(const char *s, size_t n);
char *ct_clip_tail(const char *s, size_t n);
char *ct_compact_json(yyjson_val *v, size_t max_bytes);
int64_t ct_parse_time_ms(const char *s);
const char *ct_image_mime(const uint8_t *buf, size_t len);
char *ct_base64_encode(const uint8_t *src, size_t len, size_t *out_len);
CtTurn *ct_ensure_turn(CtTranscript *tr, const char *key, int64_t at_ms);
CtTurn *ct_current_turn(CtTranscript *tr);
void ct_upsert_item(CtTranscript *tr, const CtItem *it);
void ct_reindex(CtTranscript *tr);
void ct_trim_turns(CtTranscript *tr, size_t max_turns);
void ct_block_to_item(yyjson_val *block, const char *id, const char *home_dir, CtItem *out);
void ct_apply_record(CtTranscript *tr, yyjson_val *r, const char *home_dir);
CtTranscript *ct_read_file(const char *path, int window, int64_t tail_bytes,
                                bool agent, const char *home_dir);
void ct_diff_append(CtTranscript *tr, const char *key, const char *diff_text);
const char *ct_diff_get(const CtTranscript *tr, const char *key);
char *ct_diff_all(const CtTranscript *tr);
yyjson_mut_val *ct_meta_to_json(yyjson_mut_doc *doc, const CtMeta *m);
yyjson_mut_val *ct_turn_to_json(yyjson_mut_doc *doc, const CtTurn *t);
yyjson_mut_val *ct_turns_to_json(yyjson_mut_doc *doc, const CtTurn *turns, size_t count);
void ct_work_ref_free(CtWorkRef *r);
void ct_work_index_free(CtWorkIndex *idx);
bool ct_work_index_scan(CtWorkIndex *idx, const char *path);
void ct_work_summary_free(CtWorkSummary *s);
bool ct_work_summary_read(const char *path, CtWorkSummary *out);
bool ct_fork_file(const char *path, const char *source_id, const char *title,
                     char out_child[37], char *err_buf, size_t err_cap);
bool ct_fork_file_at(const char *path, const char *source_id, const char *title,
                     const char *up_to_turn_key,
                     char out_child[37], char *err_buf, size_t err_cap);

/* --- String & memory helpers --- */

static char *ct_strdup_n(const char *s, size_t n) {
    char *out = (char *)malloc(n + 1);
    if (!out) return NULL;
    if (n > 0) memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

static char *ct_strdup(const char *s) {
    if (!s) return NULL;
    return ct_strdup_n(s, strlen(s));
}

static void ct_set_str(char **slot, const char *val) {
    if (!val) {
        free(*slot);
        *slot = NULL;
        return;
    }
    char *copy = ct_strdup(val);
    if (!copy) return;
    free(*slot);
    *slot = copy;
}

static void ct_free_str_arr(char **arr, size_t count) {
    for (size_t i = 0; i < count; i++) free(arr[i]);
    free(arr);
}

static char **ct_dup_str_arr(char *const *src, size_t count) {
    if (!src || count == 0) return NULL;
    char **out = (char **)calloc(count, sizeof(char *));
    if (!out) return NULL;
    for (size_t i = 0; i < count; i++) {
        out[i] = ct_strdup(src[i] ? src[i] : "");
    }
    return out;
}

static const char *ct_jstr(yyjson_val *obj, const char *key) {
    if (!obj || !yyjson_is_obj(obj)) return "";
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_str(v)) return "";
    return yyjson_get_str(v);
}

static bool ct_jbool(yyjson_val *obj, const char *key) {
    if (!obj || !yyjson_is_obj(obj)) return false;
    yyjson_val *v = yyjson_obj_get(obj, key);
    return v && yyjson_is_true(v);
}

static bool ct_jnum(yyjson_val *obj, const char *key, int64_t *out) {
    if (!obj || !yyjson_is_obj(obj)) return false;
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_num(v)) return false;
    if (yyjson_is_sint(v)) {
        *out = yyjson_get_sint(v);
        return true;
    }
    if (yyjson_is_uint(v)) {
        *out = (int64_t)yyjson_get_uint(v);
        return true;
    }
    *out = (int64_t)yyjson_get_real(v);
    return true;
}

/* --- UTF-8 clipping & formatting --- */

static bool ct_utf8_start(unsigned char b) {
    return (b & 0xC0u) != 0x80u;
}

char *ct_clip_plain(const char *s, size_t n) {
    if (!s) return ct_strdup("");
    size_t len = strlen(s);
    if (len <= n) return ct_strdup_n(s, len);
    size_t cut = n;
    while (cut > 0 && !ct_utf8_start((unsigned char)s[cut])) cut--;
    while (cut > 0 && isspace((unsigned char)s[cut - 1])) cut--;
    size_t start = 0;
    while (start < cut && isspace((unsigned char)s[start])) start++;
    size_t body_len = cut - start;
    /* UTF-8 horizontal ellipsis U+2026 */
    static const char kEllipsis[] = "\xE2\x80\xA6";
    char *out = (char *)malloc(body_len + 4);
    if (!out) return NULL;
    if (body_len > 0) memcpy(out, s + start, body_len);
    memcpy(out + body_len, kEllipsis, 3);
    out[body_len + 3] = '\0';
    return out;
}

char *ct_clip_head(const char *s, size_t n) {
    if (!s) return ct_strdup("");
    size_t len = strlen(s);
    if (len <= n) return ct_strdup_n(s, len);
    size_t cut = n;
    while (cut > 0 && !ct_utf8_start((unsigned char)s[cut])) cut--;
    char suffix[64];
    int slen = snprintf(suffix, sizeof(suffix), "\n\xE2\x80\xA6 (%zu more bytes)", len - cut);
    if (slen < 0) slen = 0;
    char *out = (char *)malloc(cut + (size_t)slen + 1);
    if (!out) return NULL;
    if (cut > 0) memcpy(out, s, cut);
    memcpy(out + cut, suffix, (size_t)slen);
    out[cut + (size_t)slen] = '\0';
    return out;
}

char *ct_clip_tail(const char *s, size_t n) {
    if (!s) return ct_strdup("");
    size_t len = strlen(s);
    if (len <= n) return ct_strdup_n(s, len);
    size_t cut = len - n;
    while (cut < len && !ct_utf8_start((unsigned char)s[cut])) cut++;
    char prefix[64];
    int plen = snprintf(prefix, sizeof(prefix), "\xE2\x80\xA6 (%zu earlier bytes)\n", cut);
    if (plen < 0) plen = 0;
    size_t tail_len = len - cut;
    char *out = (char *)malloc((size_t)plen + tail_len + 1);
    if (!out) return NULL;
    memcpy(out, prefix, (size_t)plen);
    if (tail_len > 0) memcpy(out + plen, s + cut, tail_len);
    out[(size_t)plen + tail_len] = '\0';
    return out;
}

static char *ct_prefix_lines(const char *s, char pre) {
    if (!s) s = "";
    size_t len = strlen(s);
    while (len > 0 && s[len - 1] == '\n') len--;
    StrBuf b;
    strbuf_init(&b);
    size_t pos = 0;
    for (;;) {
        const char *nl = (pos < len) ? (const char *)memchr(s + pos, '\n', len - pos) : NULL;
        size_t seg = nl ? (size_t)(nl - (s + pos)) : (len - pos);
        strbuf_append(&b, &pre, 1);
        if (seg > 0) strbuf_append(&b, s + pos, seg);
        char c = '\n';
        strbuf_append(&b, &c, 1);
        if (!nl) break;
        pos += seg + 1;
    }
    if (!b.data) return ct_strdup("");
    return b.data;
}

char *ct_compact_json(yyjson_val *v, size_t max_bytes) {
    if (!v || yyjson_is_null(v)) return ct_strdup("");
    size_t len = 0;
    char *raw = yyjson_val_write(v, 0, &len);
    if (!raw) return ct_strdup("");
    char *clipped = ct_clip_head(raw, max_bytes);
    free(raw);
    return clipped;
}

/* --- Lock-free RFC3339 timestamp to Unix ms --- */

static int64_t ct_days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= (m <= 2u) ? 1 : 0;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m + (m > 2u ? (unsigned)-3 : 9u)) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static bool ct_parse_digits(const char *s, size_t count, int *out) {
    int v = 0;
    for (size_t i = 0; i < count; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < '0' || c > '9') return false;
        v = v * 10 + (int)(c - '0');
    }
    *out = v;
    return true;
}

int64_t ct_parse_time_ms(const char *s) {
    if (!s) return 0;
    size_t len = strlen(s);
    if (len < 20) return 0;
    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
    if (!ct_parse_digits(s, 4, &yr) || s[4] != '-' ||
        !ct_parse_digits(s + 5, 2, &mo) || s[7] != '-' ||
        !ct_parse_digits(s + 8, 2, &dy) ||
        (s[10] != 'T' && s[10] != 't' && s[10] != ' ') ||
        !ct_parse_digits(s + 11, 2, &hr) || s[13] != ':' ||
        !ct_parse_digits(s + 14, 2, &mn) || s[16] != ':' ||
        !ct_parse_digits(s + 17, 2, &sc)) {
        return 0;
    }
    size_t pos = 19;
    int64_t ms = 0;
    if (pos < len && s[pos] == '.') {
        pos++;
        int64_t scale = 100;
        while (pos < len && s[pos] >= '0' && s[pos] <= '9') {
            if (scale > 0) {
                ms += (int64_t)(s[pos] - '0') * scale;
                scale /= 10;
            }
            pos++;
        }
    }
    int64_t tz_off = 0;
    if (pos < len && (s[pos] == 'Z' || s[pos] == 'z')) {
        pos++;
    } else if (pos + 5 <= len && (s[pos] == '+' || s[pos] == '-')) {
        int sign = (s[pos] == '-') ? -1 : 1;
        pos++;
        int tzh = 0, tzm = 0;
        if (!ct_parse_digits(s + pos, 2, &tzh)) return 0;
        pos += 2;
        if (pos < len && s[pos] == ':') pos++;
        if (pos + 2 > len || !ct_parse_digits(s + pos, 2, &tzm)) return 0;
        tz_off = (int64_t)sign * ((int64_t)tzh * 3600 + (int64_t)tzm * 60);
    } else {
        return 0;
    }
    int64_t days = ct_days_from_civil((int64_t)yr, (unsigned)mo, (unsigned)dy);
    int64_t sec = days * 86400 + (int64_t)hr * 3600 + (int64_t)mn * 60 + (int64_t)sc - tz_off;
    return sec * 1000 + ms;
}

/* --- Base64 & MIME sniffing & media caching --- */

const char *ct_image_mime(const uint8_t *buf, size_t len) {
    if (!buf || len < 4) return "";
    if (len >= 8 && buf[0] == 0x89 && buf[1] == 'P' && buf[2] == 'N' && buf[3] == 'G' &&
        buf[4] == 0x0D && buf[5] == 0x0A && buf[6] == 0x1A && buf[7] == 0x0A) {
        return "image/png";
    }
    if (buf[0] == 0xFF && buf[1] == 0xD8 && buf[2] == 0xFF) {
        return "image/jpeg";
    }
    if (len >= 6 && memcmp(buf, "GIF87a", 6) == 0) return "image/gif";
    if (len >= 6 && memcmp(buf, "GIF89a", 6) == 0) return "image/gif";
    if (len >= 12 && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "WEBP", 4) == 0) {
        return "image/webp";
    }
    return "";
}

static const char *ct_audio_mime(const uint8_t *buf, size_t len) {
    if (!buf || len < 4) return "";
    if (len >= 12 && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "WAVE", 4) == 0) {
        return "audio/wav";
    }
    if (len >= 12 && memcmp(buf, "FORM", 4) == 0 && memcmp(buf + 8, "AIFF", 4) == 0) {
        return "audio/aiff";
    }
    if (memcmp(buf, "fLaC", 4) == 0) return "audio/flac";
    if (len >= 12 && memcmp(buf + 4, "ftyp", 4) == 0) return "audio/mp4";
    if (memcmp(buf, "OggS", 4) == 0) {
        size_t scan = len < 512 ? len : 512;
        if (memmem(buf, scan, "OpusHead", 8) || memmem(buf, scan, "\x01vorbis", 7)) {
            return "audio/ogg";
        }
    }
    if (memcmp(buf, "ID3", 3) == 0) return "audio/mpeg";
    if (buf[0] == 0xFF) {
        if ((buf[1] & 0xF6u) == 0xF0u) return "audio/aac";
        if ((buf[1] & 0xE0u) == 0xE0u && (buf[1] & 0x06u) != 0 &&
            (buf[2] & 0xF0u) != 0xF0u && (buf[2] & 0xF0u) != 0 &&
            (buf[2] & 0x0Cu) != 0x0Cu) {
            return "audio/mpeg";
        }
    }
    return "";
}

char *ct_base64_encode(const uint8_t *src, size_t len, size_t *out_len) {
    static const char kB64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t enc_len = ((len + 2) / 3) * 4;
    char *out = (char *)malloc(enc_len + 1);
    if (!out) return NULL;
    size_t i = 0, j = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8) | src[i + 2];
        out[j++] = kB64[(v >> 18) & 0x3Fu];
        out[j++] = kB64[(v >> 12) & 0x3Fu];
        out[j++] = kB64[(v >> 6) & 0x3Fu];
        out[j++] = kB64[v & 0x3Fu];
        i += 3;
    }
    if (i < len) {
        uint32_t v = (uint32_t)src[i] << 16;
        if (i + 1 < len) v |= (uint32_t)src[i + 1] << 8;
        out[j++] = kB64[(v >> 18) & 0x3Fu];
        out[j++] = kB64[(v >> 12) & 0x3Fu];
        out[j++] = (i + 1 < len) ? kB64[(v >> 6) & 0x3Fu] : '=';
        out[j++] = '=';
    }
    out[j] = '\0';
    if (out_len) *out_len = j;
    return out;
}

static int ct_b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return (int)(c - 'a' + 26);
    if (c >= '0' && c <= '9') return (int)(c - '0' + 52);
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static uint8_t *ct_base64_decode(const char *src, size_t len, size_t max_bytes, size_t *out_len) {
    if (!src || len == 0 || len > (max_bytes / 3u) * 4u + (max_bytes / 16u) + 4096u) return NULL;
    size_t est = (len / 4) * 3 + 4;
    if (est > max_bytes + 4) est = max_bytes + 4;
    uint8_t *out = (uint8_t *)malloc(est);
    if (!out) return NULL;
    uint32_t accum = 0;
    int bits = 0;
    size_t pos = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        if (c == '=') break;
        int v = ct_b64_val(c);
        if (v < 0) {
            free(out);
            return NULL;
        }
        accum = (accum << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (pos >= max_bytes) {
                free(out);
                return NULL;
            }
            out[pos++] = (uint8_t)((accum >> bits) & 0xFFu);
        }
    }
    *out_len = pos;
    return out;
}

static char *ct_cache_media(const char *data, const char *home_dir, bool is_audio) {
    if (!data || !data[0] || !home_dir || !home_dir[0]) return NULL;
    size_t max_bytes = is_audio ? CT_MAX_AUDIO_BYTES : CT_MAX_IMAGE_BYTES;
    const char *b64 = data;
    if (strncmp(b64, "data:", 5) == 0) {
        const char *comma = strchr(b64, ',');
        if (!comma) return NULL;
        const char *want_pre = is_audio ? "data:audio/" : "data:image/";
        size_t wlen = strlen(want_pre);
        if ((size_t)(comma - b64) < wlen + 7 ||
            strncmp(b64, want_pre, wlen) != 0 ||
            memcmp(comma - 7, ";base64", 7) != 0) {
            return NULL;
        }
        b64 = comma + 1;
    }
    size_t dec_len = 0;
    uint8_t *raw = ct_base64_decode(b64, strlen(b64), max_bytes, &dec_len);
    if (!raw || dec_len == 0) {
        free(raw);
        return NULL;
    }
    const char *mime = is_audio ? ct_audio_mime(raw, dec_len) : ct_image_mime(raw, dec_len);
    if (!mime[0]) {
        free(raw);
        return NULL;
    }

    unsigned char digest[32];
    unsigned int dlen = 0;
    if (EVP_Digest(raw, dec_len, digest, &dlen, EVP_sha256(), NULL) != 1 || dlen != 32) {
        free(raw);
        return NULL;
    }
    static const char hex[] = "0123456789abcdef";
    char hex_s[65];
    for (int i = 0; i < 32; i++) {
        hex_s[i * 2] = hex[(digest[i] >> 4) & 0x0F];
        hex_s[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    hex_s[64] = '\0';

    char base_dir[PATH_MAX];
    snprintf(base_dir, sizeof(base_dir), "%s/.fastcontrol", home_dir);
    (void)mkdir(base_dir, 0700);
    char media_dir[PATH_MAX];
    snprintf(media_dir, sizeof(media_dir), "%s/%s", base_dir, is_audio ? "audio" : "images");
    (void)mkdir(media_dir, 0700);
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", media_dir, hex_s);

    struct stat st;
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size == dec_len) {
        free(raw);
        return ct_strdup(path);
    }
    bool ok = write_file_atomic(path, raw, dec_len, 0600);
    free(raw);
    return ok ? ct_strdup(path) : NULL;
}

typedef struct StrList {
    char **items;
    size_t count;
    size_t cap;
} StrList;

static bool ct_has_prefix_ci(const char *s, const char *pre) {
    if (!s || !pre) return false;
    while (*pre) {
        if (!*s || tolower((unsigned char)*s) != tolower((unsigned char)*pre)) return false;
        s++;
        pre++;
    }
    return true;
}

static int ct_hex_digit(unsigned char c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static bool ct_uri_percent_decode(const char *src, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0) return false;
    size_t out = 0;
    for (size_t i = 0; src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '%' && src[i + 1] != '\0' && src[i + 2] != '\0') {
            int hi = ct_hex_digit((unsigned char)src[i + 1]);
            int lo = ct_hex_digit((unsigned char)src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                unsigned char dec = (unsigned char)((hi << 4) | lo);
                if (dec == 0) return false;
                c = dec;
                i += 2;
            }
        }
        if (out + 1 >= dst_cap) return false;
        dst[out++] = (char)c;
    }
    dst[out] = '\0';
    return true;
}

static void ct_strlist_add_unique(StrList *list, const char *val, bool encoded,
                                  const char *home_dir, bool is_audio) {
    if (!val || !val[0] || list->count >= CT_MAX_ATTACH) return;
    char *owned = NULL;
    const char *src = val;
    char literal_path[PATH_MAX];
    char decoded_path[PATH_MAX];
    if (encoded || strncmp(val, "data:", 5) == 0) {
        owned = ct_cache_media(val, home_dir, is_audio);
        if (!owned) return;
        src = owned;
    } else if (ct_has_prefix_ci(src, "file://localhost/") || ct_has_prefix_ci(src, "file://")) {
        const char *raw_path = ct_has_prefix_ci(src, "file://localhost/") ? (src + 16) : (src + 7);
        size_t rlen = strlen(raw_path);
        if (rlen == 0 || rlen >= sizeof(literal_path)) return;
        memcpy(literal_path, raw_path, rlen + 1);
        struct stat fst;
        if (stat(literal_path, &fst) == 0) {
            src = literal_path;
        } else if (ct_uri_percent_decode(literal_path, decoded_path, sizeof(decoded_path))) {
            src = decoded_path;
        } else {
            src = literal_path;
        }
    }
    if (src[0] != '/' && strncmp(src, "https://", 8) != 0 && strncmp(src, "http://", 7) != 0) {
        free(owned);
        return;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->items[i], src) == 0) {
            free(owned);
            return;
        }
    }
    if (list->count >= list->cap) {
        size_t ncap = list->cap ? list->cap * 2 : 4;
        char **ni = (char **)realloc(list->items, ncap * sizeof(char *));
        if (!ni) {
            free(owned);
            return;
        }
        list->items = ni;
        list->cap = ncap;
    }
    list->items[list->count++] = owned ? owned : ct_strdup(src);
}

static bool ct_str_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle) return false;
    return strcasestr(hay, needle) != NULL;
}

static void ct_walk_media(yyjson_val *v, int depth, StrList *out, const char *home_dir, bool is_audio) {
    if (!v || depth > 8 || out->count >= CT_MAX_ATTACH) return;
    if (yyjson_is_arr(v)) {
        size_t idx, max_i;
        yyjson_val *el;
        yyjson_arr_foreach(v, idx, max_i, el) {
            ct_walk_media(el, depth + 1, out, home_dir, is_audio);
        }
        return;
    }
    if (yyjson_is_str(v)) {
        const char *s = yyjson_get_str(v);
        size_t len = yyjson_get_len(v);
        const char *pre = is_audio ? "data:audio/" : "data:image/";
        if (strncmp(s, pre, strlen(pre)) == 0) {
            ct_strlist_add_unique(out, s, false, home_dir, is_audio);
        } else if (len > 1 && len < (16u * 1024u * 1024u) && (s[0] == '{' || s[0] == '[')) {
            yyjson_doc *sub = yyjson_read(s, len, 0);
            if (sub) {
                ct_walk_media(yyjson_doc_get_root(sub), depth + 1, out, home_dir, is_audio);
                yyjson_doc_free(sub);
            }
        }
        return;
    }
    if (yyjson_is_obj(v)) {
        const char *typ = ct_jstr(v, "type");
        if (ct_str_contains_ci(typ, is_audio ? "audio" : "image")) {
            static const char *const kImgKeys[] = {"path", "savedPath", "saved_path", "imageUrl", "image_url", "url"};
            static const char *const kAudKeys[] = {"path", "savedPath", "saved_path", "audioUrl", "audio_url", "url"};
            const char *const *keys = is_audio ? kAudKeys : kImgKeys;
            for (size_t i = 0; i < 6; i++) {
                yyjson_val *kv = yyjson_obj_get(v, keys[i]);
                if (kv && yyjson_is_str(kv)) {
                    ct_strlist_add_unique(out, yyjson_get_str(kv), false, home_dir, is_audio);
                } else if (kv && yyjson_is_obj(kv)) {
                    ct_strlist_add_unique(out, ct_jstr(kv, "url"), false, home_dir, is_audio);
                }
            }
            yyjson_val *src_obj = yyjson_obj_get(v, "source");
            if (src_obj && yyjson_is_obj(src_obj)) {
                const char *st = ct_jstr(src_obj, "type");
                if (strcmp(st, "base64") == 0) {
                    const char *sd = ct_jstr(src_obj, "data");
                    if (sd[0]) ct_strlist_add_unique(out, sd, true, home_dir, is_audio);
                } else if (strcmp(st, "url") == 0) {
                    const char *su = ct_jstr(src_obj, "url");
                    if (su[0]) ct_strlist_add_unique(out, su, false, home_dir, is_audio);
                } else {
                    const char *sd = ct_jstr(src_obj, "data");
                    if (sd[0]) ct_strlist_add_unique(out, sd, true, home_dir, is_audio);
                    const char *su = ct_jstr(src_obj, "url");
                    if (su[0]) ct_strlist_add_unique(out, su, false, home_dir, is_audio);
                }
            }
            const char *data = ct_jstr(v, "data");
            if (data[0]) ct_strlist_add_unique(out, data, true, home_dir, is_audio);
            if (!is_audio && strcasecmp(typ, "imagegeneration") == 0 &&
                !ct_jstr(v, "savedPath")[0] && !ct_jstr(v, "saved_path")[0]) {
                const char *res = ct_jstr(v, "result");
                if (res[0]) ct_strlist_add_unique(out, res, true, home_dir, false);
            }
        }
        static const char *const kNested[] = {"content", "contentItems", "content_items", "result", "output"};
        for (size_t i = 0; i < 5; i++) {
            yyjson_val *child = yyjson_obj_get(v, kNested[i]);
            if (child) ct_walk_media(child, depth + 1, out, home_dir, is_audio);
        }
    }
}

static void ct_collect_claude_images(yyjson_val *v, const char *home_dir,
                                     char ***out_arr, size_t *out_count) {
    StrList list = {0};
    ct_walk_media(v, 0, &list, home_dir, false);
    *out_arr = list.items;
    *out_count = list.count;
}

static void ct_collect_audio(yyjson_val *v, const char *home_dir,
                             char ***out_arr, size_t *out_count) {
    StrList list = {0};
    ct_walk_media(v, 0, &list, home_dir, true);
    *out_arr = list.items;
    *out_count = list.count;
}

static void ct_collect_user_media(yyjson_val *content, const char *home_dir,
                                  char ***out_imgs, size_t *out_img_cnt,
                                  char ***out_auds, size_t *out_aud_cnt) {
    StrList img_list = {0};
    StrList aud_list = {0};
    if (content) {
        if (yyjson_is_arr(content)) {
            size_t idx, max_i;
            yyjson_val *el;
            yyjson_arr_foreach(content, idx, max_i, el) {
                if (yyjson_is_obj(el) && strcmp(ct_jstr(el, "type"), "tool_result") == 0) {
                    continue;
                }
                ct_walk_media(el, 0, &img_list, home_dir, false);
                ct_walk_media(el, 0, &aud_list, home_dir, true);
            }
        } else {
            ct_walk_media(content, 0, &img_list, home_dir, false);
            ct_walk_media(content, 0, &aud_list, home_dir, true);
        }
    }
    *out_imgs = img_list.items;
    *out_img_cnt = img_list.count;
    *out_auds = aud_list.items;
    *out_aud_cnt = aud_list.count;
}

/* --- Claude text extraction --- */

static char *ct_claude_text(yyjson_val *v) {
    if (!v) return ct_strdup("");
    if (yyjson_is_str(v)) return ct_strdup_n(yyjson_get_str(v), yyjson_get_len(v));
    if (!yyjson_is_arr(v)) return ct_strdup("");
    StrBuf b;
    strbuf_init(&b);
    bool first = true;
    size_t idx, max_i;
    yyjson_val *el;
    yyjson_arr_foreach(v, idx, max_i, el) {
        if (!yyjson_is_obj(el)) continue;
        if (strcmp(ct_jstr(el, "type"), "text") == 0) {
            yyjson_val *tv = yyjson_obj_get(el, "text");
            if (tv && yyjson_is_str(tv)) {
                if (!first) strbuf_append(&b, "\n", 1);
                first = false;
                strbuf_append(&b, yyjson_get_str(tv), yyjson_get_len(tv));
            }
        }
    }
    if (!b.data) return ct_strdup("");
    return b.data;
}

/* --- Struct lifecycle --- */

static void ct_question_free(CtQuestion *q) {
    free(q->id);
    free(q->header);
    free(q->question);
    ct_free_str_arr(q->options, q->option_count);
    ct_free_str_arr(q->descriptions, q->desc_count);
    memset(q, 0, sizeof(*q));
}

static void ct_request_free(CtRequest *r) {
    free(r->id);
    free(r->method);
    free(r->kind);
    free(r->title);
    free(r->body);
    for (size_t i = 0; i < r->option_count; i++) {
        free(r->options[i].id);
        free(r->options[i].label);
        free(r->options[i].kind);
    }
    free(r->options);
    for (size_t i = 0; i < r->question_count; i++) ct_question_free(&r->questions[i]);
    free(r->questions);
    memset(r, 0, sizeof(*r));
}

void ct_meta_free(CtMeta *m) {
    if (!m) return;
    free(m->provider);
    free(m->permission_mode);
    free(m->title);
    free(m->cwd);
    free(m->branch);
    free(m->model);
    free(m->effort);
    free(m->mode);
    free(m->agent_state);
    for (size_t i = 0; i < m->request_count; i++) ct_request_free(&m->requests[i]);
    free(m->requests);
    for (size_t i = 0; i < m->command_count; i++) {
        free(m->commands[i].name);
        free(m->commands[i].description);
        free(m->commands[i].input_hint);
    }
    free(m->commands);
    memset(m, 0, sizeof(*m));
}

void ct_meta_merge_commands(CtMeta *m, yyjson_val *arr) {
    if (!m || !arr || !yyjson_is_arr(arr)) return;
    size_t idx, max_i;
    yyjson_val *el;
    yyjson_arr_foreach(arr, idx, max_i, el) {
        const char *raw_name = NULL;
        const char *desc = "";
        const char *hint = "";
        if (yyjson_is_str(el)) {
            raw_name = yyjson_get_str(el);
        } else if (yyjson_is_obj(el)) {
            raw_name = ct_jstr(el, "name");
            desc = ct_jstr(el, "description");
            hint = ct_jstr(el, "inputHint");
            if (!hint[0]) hint = ct_jstr(el, "argumentHint");
            if (!hint[0]) hint = ct_jstr(el, "input_hint");
        }
        if (!raw_name) continue;
        while (*raw_name == '/') raw_name++;
        if (!raw_name[0]) continue;

        CtCommand *existing = NULL;
        for (size_t i = 0; i < m->command_count; i++) {
            if (m->commands[i].name && strcmp(m->commands[i].name, raw_name) == 0) {
                existing = &m->commands[i];
                break;
            }
        }
        if (existing) {
            if (desc[0]) ct_set_str(&existing->description, desc);
            if (hint[0]) ct_set_str(&existing->input_hint, hint);
            continue;
        }
        if (m->command_count >= 256u) continue;
        CtCommand *grown = (CtCommand *)realloc(
            m->commands, (m->command_count + 1) * sizeof(CtCommand));
        if (!grown) break;
        m->commands = grown;
        CtCommand *c = &m->commands[m->command_count++];
        c->name = ct_strdup(raw_name);
        c->description = desc[0] ? ct_strdup(desc) : NULL;
        c->input_hint = hint[0] ? ct_strdup(hint) : NULL;
    }
}

void ct_meta_copy(CtMeta *dst, const CtMeta *src) {
    ct_meta_free(dst);
    if (!src) return;
    dst->provider = ct_strdup(src->provider);
    dst->permission_mode = ct_strdup(src->permission_mode);
    dst->title = ct_strdup(src->title);
    dst->cwd = ct_strdup(src->cwd);
    dst->branch = ct_strdup(src->branch);
    dst->model = ct_strdup(src->model);
    dst->effort = ct_strdup(src->effort);
    dst->ctx_used = src->ctx_used;
    dst->ctx_max = src->ctx_max;
    dst->turn_at = src->turn_at;
    dst->has_older = src->has_older;
    dst->mode = ct_strdup(src->mode);
    dst->running = src->running;
    dst->read_only = src->read_only;
    dst->agent_state = ct_strdup(src->agent_state);
    if (src->request_count > 0) {
        dst->requests = (CtRequest *)calloc(src->request_count, sizeof(CtRequest));
        if (dst->requests) {
            dst->request_count = src->request_count;
            for (size_t i = 0; i < src->request_count; i++) {
                const CtRequest *sr = &src->requests[i];
                CtRequest *dr = &dst->requests[i];
                dr->id = ct_strdup(sr->id);
                dr->method = ct_strdup(sr->method);
                dr->kind = ct_strdup(sr->kind);
                dr->title = ct_strdup(sr->title);
                dr->body = ct_strdup(sr->body);
                if (sr->option_count > 0 && sr->options) {
                    dr->options = (CtRequestOption *)calloc(sr->option_count, sizeof(CtRequestOption));
                    if (dr->options) {
                        dr->option_count = sr->option_count;
                        for (size_t o = 0; o < sr->option_count; o++) {
                            dr->options[o].id = ct_strdup(sr->options[o].id);
                            dr->options[o].label = ct_strdup(sr->options[o].label);
                            dr->options[o].kind = ct_strdup(sr->options[o].kind);
                        }
                    }
                }
                if (sr->question_count > 0) {
                    dr->questions = (CtQuestion *)calloc(sr->question_count, sizeof(CtQuestion));
                    if (dr->questions) {
                        dr->question_count = sr->question_count;
                        for (size_t q = 0; q < sr->question_count; q++) {
                            dr->questions[q].id = ct_strdup(sr->questions[q].id);
                            dr->questions[q].header = ct_strdup(sr->questions[q].header);
                            dr->questions[q].question = ct_strdup(sr->questions[q].question);
                            dr->questions[q].options = ct_dup_str_arr(sr->questions[q].options, sr->questions[q].option_count);
                            dr->questions[q].option_count = sr->questions[q].option_count;
                            dr->questions[q].descriptions = ct_dup_str_arr(sr->questions[q].descriptions, sr->questions[q].desc_count);
                            dr->questions[q].desc_count = sr->questions[q].desc_count;
                            dr->questions[q].other = sr->questions[q].other;
                            dr->questions[q].secret = sr->questions[q].secret;
                            dr->questions[q].multi_select = sr->questions[q].multi_select;
                            dr->questions[q].free_text = sr->questions[q].free_text;
                        }
                    }
                }
            }
        }
    }
    if (src->command_count > 0 && src->commands) {
        dst->commands = (CtCommand *)calloc(src->command_count, sizeof(CtCommand));
        if (dst->commands) {
            dst->command_count = src->command_count;
            for (size_t i = 0; i < src->command_count; i++) {
                dst->commands[i].name = ct_strdup(src->commands[i].name);
                dst->commands[i].description = ct_strdup(src->commands[i].description);
                dst->commands[i].input_hint = ct_strdup(src->commands[i].input_hint);
            }
        }
    }
}

void ct_item_free(CtItem *it) {
    if (!it) return;
    free(it->id);
    free(it->k);
    free(it->text);
    free(it->title);
    free(it->body);
    free(it->status);
    free(it->phase);
    ct_free_str_arr(it->images, it->image_count);
    ct_free_str_arr(it->audio, it->audio_count);
    free(it->agent_path);
    free(it->agent_id);
    free(it->agent_kind);
    memset(it, 0, sizeof(*it));
}

void ct_item_copy(CtItem *dst, const CtItem *src) {
    ct_item_free(dst);
    if (!src) return;
    dst->id = ct_strdup(src->id);
    dst->k = ct_strdup(src->k);
    dst->text = ct_strdup(src->text);
    dst->title = ct_strdup(src->title);
    dst->body = ct_strdup(src->body);
    dst->status = ct_strdup(src->status);
    dst->has_exit = src->has_exit;
    dst->exit_code = src->exit_code;
    dst->phase = ct_strdup(src->phase);
    dst->images = ct_dup_str_arr(src->images, src->image_count);
    dst->image_count = src->image_count;
    dst->audio = ct_dup_str_arr(src->audio, src->audio_count);
    dst->audio_count = src->audio_count;
    dst->agent_path = ct_strdup(src->agent_path);
    dst->agent_id = ct_strdup(src->agent_id);
    dst->agent_kind = ct_strdup(src->agent_kind);
}

void ct_turn_free(CtTurn *t) {
    if (!t) return;
    free(t->key);
    free(t->turn_id);
    free(t->status);
    free(t->error);
    for (size_t i = 0; i < t->item_count; i++) ct_item_free(&t->items[i]);
    free(t->items);
    memset(t, 0, sizeof(*t));
}

void ct_turn_copy(CtTurn *dst, const CtTurn *src) {
    ct_turn_free(dst);
    if (!src) return;
    dst->key = ct_strdup(src->key);
    dst->turn_id = ct_strdup(src->turn_id);
    dst->status = ct_strdup(src->status);
    dst->started_at = src->started_at;
    dst->duration_ms = src->duration_ms;
    dst->error = ct_strdup(src->error);
    dst->has_diff = src->has_diff;
    if (src->item_count > 0) {
        dst->items = (CtItem *)calloc(src->item_count, sizeof(CtItem));
        if (dst->items) {
            dst->item_count = src->item_count;
            dst->item_cap = src->item_count;
            for (size_t i = 0; i < src->item_count; i++) {
                ct_item_copy(&dst->items[i], &src->items[i]);
            }
        }
    }
}

CtTranscript *ct_new(void) {
    CtTranscript *tr = (CtTranscript *)calloc(1, sizeof(*tr));
    if (!tr) return NULL;
    tr->meta.provider = ct_strdup("claude");
    tr->meta.mode = ct_strdup("tail");
    tr->meta.permission_mode = ct_strdup("default");
    tr->cur = -1;
    return tr;
}

void ct_free(CtTranscript *tr) {
    if (!tr) return;
    ct_meta_free(&tr->meta);
    for (size_t i = 0; i < tr->turn_count; i++) ct_turn_free(&tr->turns[i]);
    free(tr->turns);
    free(tr->first);
    free(tr->parent_id);
    for (size_t i = 0; i < tr->diff_count; i++) {
        free(tr->diffs[i].key);
        free(tr->diffs[i].text);
    }
    free(tr->diffs);
    for (size_t i = 0; i < tr->tool_count; i++) free(tr->tools[i].tool_id);
    free(tr->tools);
    free(tr->origin);
    free(tr);
}

/* --- Diff map --- */

void ct_diff_append(CtTranscript *tr, const char *key, const char *diff_text) {
    if (!tr || !key || !diff_text || !diff_text[0]) return;
    for (size_t i = 0; i < tr->diff_count; i++) {
        if (strcmp(tr->diffs[i].key, key) == 0) {
            size_t old_len = strlen(tr->diffs[i].text);
            size_t add_len = strlen(diff_text);
            char *next = (char *)realloc(tr->diffs[i].text, old_len + add_len + 2);
            if (!next) return;
            memcpy(next + old_len, diff_text, add_len);
            next[old_len + add_len] = '\n';
            next[old_len + add_len + 1] = '\0';
            tr->diffs[i].text = next;
            return;
        }
    }
    if (tr->diff_count >= tr->diff_cap) {
        size_t ncap = tr->diff_cap ? tr->diff_cap * 2 : 8;
        CtDiff *nd = (CtDiff *)realloc(tr->diffs, ncap * sizeof(CtDiff));
        if (!nd) return;
        tr->diffs = nd;
        tr->diff_cap = ncap;
    }
    size_t add_len = strlen(diff_text);
    char *txt = (char *)malloc(add_len + 2);
    if (!txt) return;
    memcpy(txt, diff_text, add_len);
    txt[add_len] = '\n';
    txt[add_len + 1] = '\0';
    tr->diffs[tr->diff_count].key = ct_strdup(key);
    tr->diffs[tr->diff_count].text = txt;
    tr->diff_count++;
}

const char *ct_diff_get(const CtTranscript *tr, const char *key) {
    if (!tr || !key) return "";
    for (size_t i = 0; i < tr->diff_count; i++) {
        if (strcmp(tr->diffs[i].key, key) == 0) return tr->diffs[i].text;
    }
    return "";
}

static int ct_diff_cmp(const void *a, const void *b) {
    const CtDiff *const *da = (const CtDiff *const *)a;
    const CtDiff *const *db = (const CtDiff *const *)b;
    return strcmp((*da)->key, (*db)->key);
}

char *ct_diff_all(const CtTranscript *tr) {
    if (!tr || tr->diff_count == 0) return ct_strdup("");
    const CtDiff **ptrs = (const CtDiff **)malloc(tr->diff_count * sizeof(*ptrs));
    if (!ptrs) return ct_strdup("");
    for (size_t i = 0; i < tr->diff_count; i++) ptrs[i] = &tr->diffs[i];
    qsort(ptrs, tr->diff_count, sizeof(*ptrs), ct_diff_cmp);
    StrBuf b;
    strbuf_init(&b);
    for (size_t i = 0; i < tr->diff_count; i++) {
        strbuf_append_str(&b, ptrs[i]->text);
    }
    free(ptrs);
    return b.data ? b.data : ct_strdup("");
}

/* --- Turn / item manipulation --- */

static void ct_tool_record(CtTranscript *tr, const char *tool_id, size_t ti, size_t ii) {
    if (!tool_id || !tool_id[0]) return;
    for (size_t i = 0; i < tr->tool_count; i++) {
        if (strcmp(tr->tools[i].tool_id, tool_id) == 0) {
            tr->tools[i].turn_idx = ti;
            tr->tools[i].item_idx = ii;
            return;
        }
    }
    if (tr->tool_count >= tr->tool_cap) {
        size_t ncap = tr->tool_cap ? tr->tool_cap * 2 : 32;
        CtToolPos *nt = (CtToolPos *)realloc(tr->tools, ncap * sizeof(CtToolPos));
        if (!nt) return;
        tr->tools = nt;
        tr->tool_cap = ncap;
    }
    tr->tools[tr->tool_count].tool_id = ct_strdup(tool_id);
    tr->tools[tr->tool_count].turn_idx = ti;
    tr->tools[tr->tool_count].item_idx = ii;
    tr->tool_count++;
}

static bool ct_tool_find(const CtTranscript *tr, const char *tool_id, size_t *out_ti, size_t *out_ii) {
    if (!tool_id || !tool_id[0]) return false;
    for (size_t i = tr->tool_count; i > 0; i--) {
        if (strcmp(tr->tools[i - 1].tool_id, tool_id) == 0) {
            *out_ti = tr->tools[i - 1].turn_idx;
            *out_ii = tr->tools[i - 1].item_idx;
            return true;
        }
    }
    return false;
}

static bool ct_is_tool_kind(const char *k) {
    if (!k) return false;
    return strcmp(k, "cmd") == 0 || strcmp(k, "file") == 0 ||
           strcmp(k, "tool") == 0 || strcmp(k, "agent") == 0;
}

CtTurn *ct_ensure_turn(CtTranscript *tr, const char *key, int64_t at_ms) {
    char fallback[64];
    if (!key || !key[0]) {
        snprintf(fallback, sizeof(fallback), "history-%zu", tr->turn_count);
        key = fallback;
    }
    for (size_t i = 0; i < tr->turn_count; i++) {
        if (strcmp(tr->turns[i].key, key) == 0) {
            tr->cur = (int)i;
            return &tr->turns[i];
        }
    }
    if (tr->turn_count >= tr->turn_cap) {
        size_t ncap = tr->turn_cap ? tr->turn_cap * 2 : 16;
        CtTurn *nt = (CtTurn *)realloc(tr->turns, ncap * sizeof(CtTurn));
        if (!nt) return NULL;
        tr->turns = nt;
        tr->turn_cap = ncap;
    }
    CtTurn *t = &tr->turns[tr->turn_count];
    memset(t, 0, sizeof(*t));
    t->key = ct_strdup(key);
    t->turn_id = ct_strdup(key);
    t->started_at = at_ms;
    t->status = ct_strdup("completed");
    tr->cur = (int)tr->turn_count;
    tr->turn_count++;
    return t;
}

CtTurn *ct_current_turn(CtTranscript *tr) {
    if (tr->cur < 0 || (size_t)tr->cur >= tr->turn_count) {
        return ct_ensure_turn(tr, "earlier", 0);
    }
    return &tr->turns[tr->cur];
}

void ct_upsert_item(CtTranscript *tr, const CtItem *it) {
    CtTurn *t = ct_current_turn(tr);
    if (!t || !it) return;
    if (it->id && it->id[0]) {
        for (size_t i = 0; i < t->item_count; i++) {
            if (t->items[i].id && strcmp(t->items[i].id, it->id) == 0) {
                ct_item_copy(&t->items[i], it);
                if (ct_is_tool_kind(it->k)) {
                    ct_tool_record(tr, it->id, (size_t)tr->cur, i);
                }
                return;
            }
        }
    }
    if (t->item_count >= t->item_cap) {
        size_t ncap = t->item_cap ? t->item_cap * 2 : 8;
        CtItem *ni = (CtItem *)realloc(t->items, ncap * sizeof(CtItem));
        if (!ni) return;
        t->items = ni;
        t->item_cap = ncap;
    }
    memset(&t->items[t->item_count], 0, sizeof(CtItem));
    ct_item_copy(&t->items[t->item_count], it);
    size_t idx = t->item_count++;
    if (ct_is_tool_kind(it->k) && it->id && it->id[0]) {
        ct_tool_record(tr, it->id, (size_t)tr->cur, idx);
    }
}

void ct_reindex(CtTranscript *tr) {
    if (!tr) return;
    for (size_t i = 0; i < tr->tool_count; i++) free(tr->tools[i].tool_id);
    tr->tool_count = 0;
    tr->cur = tr->turn_count > 0 ? (int)(tr->turn_count - 1) : -1;
    for (size_t ti = 0; ti < tr->turn_count; ti++) {
        const CtTurn *t = &tr->turns[ti];
        for (size_t ii = 0; ii < t->item_count; ii++) {
            if (ct_is_tool_kind(t->items[ii].k) && t->items[ii].id && t->items[ii].id[0]) {
                ct_tool_record(tr, t->items[ii].id, ti, ii);
            }
        }
    }
}

void ct_trim_turns(CtTranscript *tr, size_t max_turns) {
    if (!tr || tr->turn_count <= max_turns) return;
    size_t drop = tr->turn_count - max_turns;
    for (size_t i = 0; i < drop; i++) {
        ct_turn_free(&tr->turns[i]);
    }
    memmove(tr->turns, tr->turns + drop, max_turns * sizeof(CtTurn));
    tr->turn_count = max_turns;
    tr->more = true;
    tr->meta.has_older = true;
    ct_reindex(tr);
}

/* --- Content block conversion (exact claude_transcript.go parity) --- */

void ct_block_to_item(yyjson_val *block, const char *id, const char *home_dir, CtItem *out) {
    memset(out, 0, sizeof(*out));
    if (!block || !yyjson_is_obj(block)) return;
    out->id = ct_strdup(id ? id : "");

    const char *btype = ct_jstr(block, "type");
    if (strcmp(btype, "text") == 0) {
        out->k = ct_strdup("assistant");
        out->text = ct_strdup(ct_jstr(block, "text"));
    } else if (strcmp(btype, "thinking") == 0) {
        out->k = ct_strdup("reasoning");
        out->text = ct_strdup(ct_jstr(block, "thinking"));
    } else if (ct_str_contains_ci(btype, "image")) {
        ct_collect_claude_images(block, home_dir, &out->images, &out->image_count);
        if (out->image_count > 0) {
            out->k = ct_strdup("image");
            out->title = ct_strdup("Image");
        }
    } else if (ct_str_contains_ci(btype, "audio")) {
        ct_collect_audio(block, home_dir, &out->audio, &out->audio_count);
        if (out->audio_count > 0) {
            out->k = ct_strdup("tool");
            out->title = ct_strdup("Audio");
        }
    } else if (strcmp(btype, "tool_use") == 0) {
        const char *tid = ct_jstr(block, "id");
        if (tid[0]) ct_set_str(&out->id, tid);
        out->status = ct_strdup("inProgress");
        yyjson_val *input = yyjson_obj_get(block, "input");
        const char *name = ct_jstr(block, "name");
        if (strcmp(name, "Bash") == 0) {
            out->k = ct_strdup("cmd");
            out->title = ct_strdup(ct_jstr(input, "command"));
        } else if (strcmp(name, "Edit") == 0 || strcmp(name, "Write") == 0 || strcmp(name, "MultiEdit") == 0) {
            out->k = ct_strdup("file");
            const char *path = ct_jstr(input, "file_path");
            if (!path[0]) path = ct_jstr(input, "path");
            bool is_write = (strcmp(name, "Write") == 0);
            StrBuf tbuf;
            strbuf_init(&tbuf);
            strbuf_append_str(&tbuf, is_write ? "A " : "M ");
            strbuf_append_str(&tbuf, path);
            out->title = tbuf.data;

            const char *old_s = ct_jstr(input, "old_string");
            const char *new_s = is_write ? ct_jstr(input, "content") : ct_jstr(input, "new_string");
            char *pold = ct_prefix_lines(old_s, '-');
            char *pnew = ct_prefix_lines(new_s, '+');
            StrBuf bbuf;
            strbuf_init(&bbuf);
            strbuf_append_str(&bbuf, "--- ");
            strbuf_append_str(&bbuf, path);
            strbuf_append_str(&bbuf, "\n+++ ");
            strbuf_append_str(&bbuf, path);
            strbuf_append_str(&bbuf, "\n");
            strbuf_append_str(&bbuf, pold ? pold : "");
            strbuf_append_str(&bbuf, pnew ? pnew : "");
            free(pold);
            free(pnew);
            out->body = bbuf.data;
        } else if (strcmp(name, "Agent") == 0 || strcmp(name, "Task") == 0) {
            out->k = ct_strdup("agent");
            out->title = ct_strdup(ct_jstr(input, "description"));
            const char *res = ct_jstr(input, "resume");
            out->agent_id = ct_strdup(res[0] ? res : (out->id ? out->id : ""));
        } else if (strcmp(name, "WebSearch") == 0) {
            out->k = ct_strdup("search");
            out->title = ct_strdup(ct_jstr(input, "query"));
        } else {
            out->k = ct_strdup("tool");
            out->title = ct_strdup(name);
            out->body = ct_compact_json(input, CT_MAX_ARGS);
        }
    }
}

void ct_apply_record(CtTranscript *tr, yyjson_val *r, const char *home_dir) {
    if (!tr || !r || !yyjson_is_obj(r)) return;
    if (ct_jbool(r, "isSidechain") && !tr->agent) return;

    yyjson_val *forked = yyjson_obj_get(r, "forkedFrom");
    if (forked && yyjson_is_obj(forked)) {
        const char *parent = ct_jstr(forked, "sessionId");
        const char *sid = ct_jstr(r, "sessionId");
        if (parent[0] && strcmp(parent, sid) != 0) {
            ct_set_str(&tr->parent_id, parent);
        }
    }

    const char *cwd = ct_jstr(r, "cwd");
    if (cwd[0]) ct_set_str(&tr->meta.cwd, cwd);
    const char *branch = ct_jstr(r, "gitBranch");
    if (branch[0]) ct_set_str(&tr->meta.branch, branch);
    const char *effort = ct_jstr(r, "effort");
    if (effort[0]) ct_set_str(&tr->meta.effort, effort);
    const char *entrypoint = ct_jstr(r, "entrypoint");
    if (entrypoint[0]) {
        if (strcmp(entrypoint, "cli") == 0 || strncmp(entrypoint, "sdk-", 4) == 0 ||
            strcmp(entrypoint, "headless") == 0) {
            if (!tr->origin || !tr->origin[0]) {
                ct_set_str(&tr->origin, "cli");
            }
        } else {
            ct_set_str(&tr->origin, "app");
        }
    }

    const char *rtype = ct_jstr(r, "type");
    if (strcmp(rtype, "custom-title") == 0) {
        ct_set_str(&tr->meta.title, ct_jstr(r, "customTitle"));
    } else if (strcmp(rtype, "summary") == 0) {
        if (!tr->meta.title || !tr->meta.title[0]) {
            ct_set_str(&tr->meta.title, ct_jstr(r, "summary"));
        }
    } else if (strcmp(rtype, "permission-mode") == 0) {
        ct_set_str(&tr->meta.permission_mode, ct_jstr(r, "permissionMode"));
    } else if (strcmp(rtype, "cost-state") == 0) {
        yyjson_val *mu = yyjson_obj_get(r, "modelUsage");
        if (mu && yyjson_is_obj(mu)) {
            size_t idx, max_i;
            yyjson_val *k, *u;
            yyjson_obj_foreach(mu, idx, max_i, k, u) {
                (void)k;
                int64_t cw = 0;
                if (ct_jnum(u, "contextWindow", &cw)) {
                    tr->meta.ctx_max = cw;
                }
            }
        }
    } else if (strcmp(rtype, "system") == 0) {
        const char *sub = ct_jstr(r, "subtype");
        if (strcmp(sub, "turn_duration") == 0) {
            CtTurn *t = ct_current_turn(tr);
            if (t) {
                int64_t dur = 0;
                if (ct_jnum(r, "durationMs", &dur)) t->duration_ms = dur;
                ct_set_str(&t->status, "completed");
            }
        } else if (strcmp(sub, "compact_boundary") == 0) {
            CtItem it = {0};
            it.id = ct_strdup(ct_jstr(r, "uuid"));
            it.k = ct_strdup("info");
            it.text = ct_strdup("Context Compacted");
            ct_upsert_item(tr, &it);
            ct_item_free(&it);
        } else if (strcmp(sub, "init") == 0) {
            yyjson_val *sc = yyjson_obj_get(r, "slash_commands");
            if (sc) ct_meta_merge_commands(&tr->meta, sc);
            yyjson_val *cmds = yyjson_obj_get(r, "commands");
            if (cmds) ct_meta_merge_commands(&tr->meta, cmds);
        }
    } else if (strcmp(rtype, "user") == 0) {
        if (ct_jbool(r, "isMeta")) return;
        yyjson_val *msg = yyjson_obj_get(r, "message");
        yyjson_val *content = (msg && yyjson_is_obj(msg)) ? yyjson_obj_get(msg, "content") : NULL;
        char *text = ct_claude_text(content);
        char **images = NULL;
        size_t img_cnt = 0;
        char **audio = NULL;
        size_t aud_cnt = 0;
        ct_collect_user_media(content, home_dir, &images, &img_cnt, &audio, &aud_cnt);

        if ((text && text[0]) || img_cnt > 0 || aud_cnt > 0) {
            const char *key = ct_jstr(r, "uuid");
            if (!key[0]) key = ct_jstr(r, "promptId");
            int64_t ts_ms = ct_parse_time_ms(ct_jstr(r, "timestamp"));
            ct_ensure_turn(tr, key, ts_ms);
            CtItem it = {0};
            it.id = ct_strdup(key);
            it.k = ct_strdup("user");
            it.text = text;
            it.images = images;
            it.image_count = img_cnt;
            it.audio = audio;
            it.audio_count = aud_cnt;
            ct_upsert_item(tr, &it);
            if (!tr->first || !tr->first[0]) {
                free(tr->first);
                tr->first = ct_clip_plain(text, 160);
            }
            ct_item_free(&it);
        } else {
            free(text);
            ct_free_str_arr(images, img_cnt);
            ct_free_str_arr(audio, aud_cnt);
        }

        if (content && yyjson_is_arr(content)) {
            yyjson_val *tur = yyjson_obj_get(r, "toolUseResult");
            size_t idx, max_i;
            yyjson_val *b;
            yyjson_arr_foreach(content, idx, max_i, b) {
                if (!yyjson_is_obj(b) || strcmp(ct_jstr(b, "type"), "tool_result") != 0) continue;
                const char *tuid = ct_jstr(b, "tool_use_id");
                size_t ti = 0, ii = 0;
                if (!ct_tool_find(tr, tuid, &ti, &ii)) continue;
                if (ti >= tr->turn_count || ii >= tr->turns[ti].item_count) continue;
                CtItem *item = &tr->turns[ti].items[ii];

                const char *agent_id = ct_jstr(tur, "agentId");
                if (agent_id[0] && item->k && strcmp(item->k, "agent") == 0) {
                    ct_set_str(&item->agent_id, agent_id);
                }
                const char *bg_id = ct_jstr(tur, "backgroundTaskId");
                if (bg_id[0] && item->k && strcmp(item->k, "cmd") == 0) {
                    ct_set_str(&item->k, "agent");
                    ct_set_str(&item->agent_id, bg_id);
                    ct_set_str(&item->agent_kind, "command");
                }
                const char *task_id = ct_jstr(tur, "taskId");
                const char *task_type = ct_jstr(tur, "taskType");
                if (task_id[0] && (strcmp(task_type, "workflow") == 0 ||
                                   strcmp(task_type, "local_workflow") == 0)) {
                    ct_set_str(&item->k, "agent");
                    ct_set_str(&item->agent_id, task_id);
                    ct_set_str(&item->agent_kind, "workflow");
                }

                ct_set_str(&item->status, "completed");
                yyjson_val *bc = yyjson_obj_get(b, "content");
                if (!item->k || strcmp(item->k, "file") != 0) {
                    char *raw_txt = ct_claude_text(bc);
                    free(item->body);
                    item->body = ct_clip_tail(raw_txt, CT_MAX_OUTPUT);
                    free(raw_txt);
                }
                ct_free_str_arr(item->images, item->image_count);
                item->images = NULL;
                item->image_count = 0;
                ct_collect_claude_images(bc, home_dir, &item->images, &item->image_count);

                ct_free_str_arr(item->audio, item->audio_count);
                item->audio = NULL;
                item->audio_count = 0;
                ct_collect_audio(bc, home_dir, &item->audio, &item->audio_count);

                if (ct_jbool(b, "is_error")) {
                    ct_set_str(&item->status, "failed");
                    item->has_exit = true;
                    item->exit_code = 1;
                }
                if (item->k && strcmp(item->k, "cmd") == 0) {
                    int64_t code = 0;
                    if (ct_jnum(tur, "exitCode", &code)) {
                        item->has_exit = true;
                        item->exit_code = (int)code;
                    }
                    if (!item->has_exit) {
                        item->has_exit = true;
                        item->exit_code = 0;
                    }
                }
            }
        }
    } else if (strcmp(rtype, "assistant") == 0) {
        yyjson_val *msg = yyjson_obj_get(r, "message");
        if (msg && yyjson_is_obj(msg)) {
            const char *model = ct_jstr(msg, "model");
            if (model[0]) ct_set_str(&tr->meta.model, model);
            yyjson_val *usage = yyjson_obj_get(msg, "usage");
            if (usage && yyjson_is_obj(usage)) {
                int64_t inp = 0, rd = 0, cr = 0;
                (void)ct_jnum(usage, "input_tokens", &inp);
                (void)ct_jnum(usage, "cache_read_input_tokens", &rd);
                (void)ct_jnum(usage, "cache_creation_input_tokens", &cr);
                if (inp + rd + cr > 0) tr->meta.ctx_used = inp + rd + cr;
            }
            const char *base = ct_jstr(msg, "id");
            if (!base[0]) base = ct_jstr(r, "uuid");
            int64_t api_idx = 0;
            bool has_api_idx = ct_jnum(r, "apiBlockIndex", &api_idx);
            yyjson_val *content = yyjson_obj_get(msg, "content");
            if (content && yyjson_is_arr(content)) {
                size_t arr_n = yyjson_arr_size(content);
                size_t idx, max_i;
                yyjson_val *blk;
                yyjson_arr_foreach(content, idx, max_i, blk) {
                    int64_t bi = has_api_idx ? (api_idx + (int64_t)idx) : (int64_t)idx;
                    char id_buf[256];
                    snprintf(id_buf, sizeof(id_buf), "%s:%" PRId64, base, bi);
                    CtItem it;
                    ct_block_to_item(blk, id_buf, home_dir, &it);
                    if (it.k && it.k[0]) {
                        /*
                         * When a single-block assistant record lacks apiBlockIndex and
                         * shares a message id with earlier blocks in the current turn,
                         * avoid clobbering a different block kind at <base>:0 or
                         * duplicating an already-streamed <base>:N block of the same kind.
                         */
                        if (!has_api_idx && arr_n == 1 && base[0] && it.id && strcmp(it.id, id_buf) == 0) {
                            CtTurn *cur = ct_current_turn(tr);
                            if (cur) {
                                size_t base_len = strlen(base);
                                const char *reuse_id = NULL;
                                bool slot0_conflict = false;
                                int64_t max_slot = -1;
                                for (size_t ii = 0; ii < cur->item_count; ii++) {
                                    const CtItem *ex = &cur->items[ii];
                                    if (!ex->id || strncmp(ex->id, base, base_len) != 0 ||
                                        ex->id[base_len] != ':') {
                                        continue;
                                    }
                                    char *ep = NULL;
                                    long long slot = strtoll(ex->id + base_len + 1, &ep, 10);
                                    if (ep && *ep == '\0' && slot >= 0 && (int64_t)slot > max_slot) {
                                        max_slot = (int64_t)slot;
                                    }
                                    if (strcmp(ex->id, id_buf) == 0 &&
                                        (!ex->k || strcmp(ex->k, it.k) != 0)) {
                                        slot0_conflict = true;
                                    }
                                    if (ex->k && strcmp(ex->k, it.k) == 0) {
                                        const char *et = ex->text ? ex->text : "";
                                        const char *nt = it.text ? it.text : "";
                                        size_t el = strlen(et);
                                        size_t nl = strlen(nt);
                                        if ((el == nl && strcmp(et, nt) == 0) ||
                                            (el > 0 && nl > el && memcmp(nt, et, el) == 0) ||
                                            (nl > 0 && el > nl && memcmp(et, nt, nl) == 0)) {
                                            reuse_id = ex->id;
                                        }
                                    }
                                }
                                if (reuse_id) {
                                    ct_set_str(&it.id, reuse_id);
                                } else if (slot0_conflict) {
                                    char alt_id[256];
                                    snprintf(alt_id, sizeof(alt_id), "%s:%" PRId64, base, max_slot + 1);
                                    ct_set_str(&it.id, alt_id);
                                }
                            }
                        }
                        ct_upsert_item(tr, &it);
                        if (strcmp(it.k, "file") == 0) {
                            CtTurn *cur = ct_current_turn(tr);
                            if (cur) {
                                cur->has_diff = true;
                                ct_diff_append(tr, cur->key, it.body ? it.body : "");
                            }
                        }
                    }
                    ct_item_free(&it);
                }
            }
        }
    }

    if ((!tr->meta.title || !tr->meta.title[0]) && tr->first && tr->first[0]) {
        ct_set_str(&tr->meta.title, tr->first);
    }
}

/* --- Tail-seeking JSONL transcript reader (handles multi-GB files in ms) --- */

static void ct_apply_json_line(CtTranscript *tr, const char *line, size_t len, const char *home_dir) {
    if (len < 2) return;
    yyjson_doc *doc = yyjson_read(line, len, 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (root && yyjson_is_obj(root)) {
        ct_apply_record(tr, root, home_dir);
    }
    yyjson_doc_free(doc);
}

CtTranscript *ct_read_file(const char *path, int window, int64_t tail_bytes,
                                bool agent, const char *home_dir) {
    if (!path || !path[0]) return NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return NULL;
    }

    int64_t file_size = (int64_t)st.st_size;
    int64_t start = file_size - tail_bytes;
    if (start < 0) start = 0;

    CtTranscript *tr = ct_new();
    if (!tr) {
        close(fd);
        return NULL;
    }
    tr->agent = agent;
    tr->more = (start > 0);

    /* When tail-seeking, inspect the first 64 KiB for head metadata (title/cwd/branch/first/parentId) */
    if (start > 0) {
        char *head = (char *)malloc(65536);
        if (head) {
            ssize_t hn = pread(fd, head, 65536, 0);
            if (hn > 0) {
                size_t pos = 0;
                size_t total = (size_t)hn;
                while (pos < total) {
                    const char *nl = (const char *)memchr(head + pos, '\n', total - pos);
                    if (!nl) break;
                    ct_apply_json_line(tr, head + pos, (size_t)(nl - (head + pos)), home_dir);
                    pos = (size_t)(nl - head) + 1;
                }
            }
            free(head);
        }
        for (size_t i = 0; i < tr->turn_count; i++) ct_turn_free(&tr->turns[i]);
        tr->turn_count = 0;
        tr->cur = -1;
        for (size_t i = 0; i < tr->diff_count; i++) {
            free(tr->diffs[i].key);
            free(tr->diffs[i].text);
        }
        tr->diff_count = 0;
        for (size_t i = 0; i < tr->tool_count; i++) free(tr->tools[i].tool_id);
        tr->tool_count = 0;
    }

    if (lseek(fd, (off_t)start, SEEK_SET) < 0) {
        close(fd);
        ct_free(tr);
        return NULL;
    }

    char *rbuf = (char *)malloc(65536);
    if (!rbuf) {
        close(fd);
        ct_free(tr);
        return NULL;
    }
    StrBuf lbuf;
    strbuf_init(&lbuf);
    bool skip_first = (start > 0);
    bool oversized = false;

    for (;;) {
        ssize_t n = read(fd, rbuf, 65536);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        size_t pos = 0;
        size_t total = (size_t)n;
        while (pos < total) {
            const char *chunk = rbuf + pos;
            size_t rem = total - pos;
            const char *nl = (const char *)memchr(chunk, '\n', rem);
            size_t seg = nl ? (size_t)(nl - chunk) : rem;

            if (skip_first) {
                if (nl) {
                    skip_first = false;
                    pos += seg + 1;
                } else {
                    pos = total;
                }
                continue;
            }

            if (lbuf.len == 0 && !oversized && nl) {
                ct_apply_json_line(tr, chunk, seg, home_dir);
                pos += seg + 1;
                continue;
            }

            if (!oversized) {
                if (lbuf.len + seg > CT_MAX_LINE_BYTES) {
                    oversized = true;
                    lbuf.len = 0;
                } else if (!strbuf_append(&lbuf, chunk, seg)) {
                    oversized = true;
                    lbuf.len = 0;
                }
            }
            if (nl) {
                if (!oversized && lbuf.len > 0) {
                    ct_apply_json_line(tr, lbuf.data, lbuf.len, home_dir);
                }
                lbuf.len = 0;
                oversized = false;
                pos += seg + 1;
            } else {
                pos = total;
            }
        }
    }

    if (!skip_first && !oversized && lbuf.len > 0) {
        ct_apply_json_line(tr, lbuf.data, lbuf.len, home_dir);
    }

    strbuf_free(&lbuf);
    free(rbuf);
    close(fd);

    if (window > 0 && tr->turn_count > (size_t)window) {
        ct_trim_turns(tr, (size_t)window);
    }
    ct_reindex(tr);
    tr->meta.has_older = tr->more;
    return tr;
}

/* --- JSON serialization via yyjson_mut_doc (exact Go schema) --- */

static void ct_add_str_opt(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *k, const char *v) {
    if (v && v[0]) yyjson_mut_obj_add_strcpy(doc, obj, k, v);
}

static yyjson_mut_val *ct_str_arr_to_json(yyjson_mut_doc *doc, char *const *arr, size_t count) {
    yyjson_mut_val *a = yyjson_mut_arr(doc);
    for (size_t i = 0; i < count; i++) {
        yyjson_mut_arr_add_strcpy(doc, a, arr[i] ? arr[i] : "");
    }
    return a;
}

yyjson_mut_val *ct_meta_to_json(yyjson_mut_doc *doc, const CtMeta *m) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    if (!m) return o;
    ct_add_str_opt(doc, o, "provider", m->provider);
    ct_add_str_opt(doc, o, "permissionMode", m->permission_mode);
    yyjson_mut_obj_add_strcpy(doc, o, "title", m->title ? m->title : "");
    ct_add_str_opt(doc, o, "cwd", m->cwd);
    ct_add_str_opt(doc, o, "branch", m->branch);
    ct_add_str_opt(doc, o, "model", m->model);
    ct_add_str_opt(doc, o, "effort", m->effort);
    if (m->ctx_used != 0) yyjson_mut_obj_add_sint(doc, o, "ctxUsed", m->ctx_used);
    if (m->ctx_max != 0) yyjson_mut_obj_add_sint(doc, o, "ctxMax", m->ctx_max);
    if (m->turn_at != 0) yyjson_mut_obj_add_sint(doc, o, "turnAt", m->turn_at);
    if (m->has_older) yyjson_mut_obj_add_bool(doc, o, "hasOlder", true);
    yyjson_mut_obj_add_strcpy(doc, o, "mode", m->mode ? m->mode : "tail");
    yyjson_mut_obj_add_bool(doc, o, "running", m->running);
    if (m->read_only) yyjson_mut_obj_add_bool(doc, o, "readOnly", true);
    ct_add_str_opt(doc, o, "agentState", m->agent_state);

    if (m->request_count > 0) {
        yyjson_mut_val *reqs = yyjson_mut_arr(doc);
        for (size_t i = 0; i < m->request_count; i++) {
            const CtRequest *r = &m->requests[i];
            yyjson_mut_val *ro = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, ro, "id", r->id ? r->id : "");
            yyjson_mut_obj_add_strcpy(doc, ro, "method", r->method ? r->method : "");
            yyjson_mut_obj_add_strcpy(doc, ro, "kind", r->kind ? r->kind : "");
            yyjson_mut_obj_add_strcpy(doc, ro, "title", r->title ? r->title : "");
            ct_add_str_opt(doc, ro, "body", r->body);
            if (r->option_count > 0 && r->options) {
                yyjson_mut_val *opts = yyjson_mut_arr(doc);
                for (size_t oi = 0; oi < r->option_count; oi++) {
                    const CtRequestOption *opt = &r->options[oi];
                    if (!opt->id || !opt->id[0]) continue;
                    yyjson_mut_val *oo = yyjson_mut_obj(doc);
                    const char *lbl = (opt->label && opt->label[0]) ? opt->label : opt->id;
                    yyjson_mut_obj_add_strcpy(doc, oo, "id", opt->id);
                    yyjson_mut_obj_add_strcpy(doc, oo, "optionId", opt->id);
                    yyjson_mut_obj_add_strcpy(doc, oo, "label", lbl);
                    yyjson_mut_obj_add_strcpy(doc, oo, "name", lbl);
                    ct_add_str_opt(doc, oo, "kind", opt->kind);
                    yyjson_mut_arr_append(opts, oo);
                }
                if (yyjson_mut_arr_size(opts) > 0) {
                    yyjson_mut_obj_add_val(doc, ro, "options", opts);
                }
            }
            if (r->question_count > 0) {
                yyjson_mut_val *qs = yyjson_mut_arr(doc);
                for (size_t q = 0; q < r->question_count; q++) {
                    const CtQuestion *qq = &r->questions[q];
                    yyjson_mut_val *qo = yyjson_mut_obj(doc);
                    yyjson_mut_obj_add_strcpy(doc, qo, "id", qq->id ? qq->id : "");
                    yyjson_mut_obj_add_strcpy(doc, qo, "header", qq->header ? qq->header : "");
                    yyjson_mut_obj_add_strcpy(doc, qo, "question", qq->question ? qq->question : "");
                    if (qq->option_count > 0) {
                        yyjson_mut_obj_add_val(doc, qo, "options",
                                               ct_str_arr_to_json(doc, qq->options, qq->option_count));
                    }
                    if (qq->desc_count > 0) {
                        yyjson_mut_obj_add_val(doc, qo, "descriptions",
                                               ct_str_arr_to_json(doc, qq->descriptions, qq->desc_count));
                    }
                    if (qq->other) yyjson_mut_obj_add_bool(doc, qo, "other", true);
                    if (qq->secret) yyjson_mut_obj_add_bool(doc, qo, "secret", true);
                    if (qq->multi_select) yyjson_mut_obj_add_bool(doc, qo, "multiSelect", true);
                    if (qq->free_text) yyjson_mut_obj_add_bool(doc, qo, "freeText", true);
                    yyjson_mut_arr_append(qs, qo);
                }
                yyjson_mut_obj_add_val(doc, ro, "questions", qs);
            }
            yyjson_mut_arr_append(reqs, ro);
        }
        yyjson_mut_obj_add_val(doc, o, "requests", reqs);
    }

    if (m->command_count > 0 && m->commands) {
        yyjson_mut_val *cmds = yyjson_mut_arr(doc);
        for (size_t i = 0; i < m->command_count; i++) {
            const CtCommand *c = &m->commands[i];
            if (!c->name || !c->name[0]) continue;
            yyjson_mut_val *co = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, co, "name", c->name);
            ct_add_str_opt(doc, co, "description", c->description);
            ct_add_str_opt(doc, co, "inputHint", c->input_hint);
            yyjson_mut_arr_append(cmds, co);
        }
        if (yyjson_mut_arr_size(cmds) > 0) {
            yyjson_mut_obj_add_val(doc, o, "commands", cmds);
        }
    }
    return o;
}

static yyjson_mut_val *ct_item_to_json(yyjson_mut_doc *doc, const CtItem *it) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, o, "id", it->id ? it->id : "");
    yyjson_mut_obj_add_strcpy(doc, o, "k", it->k ? it->k : "");
    ct_add_str_opt(doc, o, "text", it->text);
    ct_add_str_opt(doc, o, "title", it->title);
    ct_add_str_opt(doc, o, "body", it->body);
    ct_add_str_opt(doc, o, "status", it->status);
    if (it->has_exit) yyjson_mut_obj_add_int(doc, o, "exit", it->exit_code);
    ct_add_str_opt(doc, o, "phase", it->phase);
    if (it->image_count > 0) {
        yyjson_mut_obj_add_val(doc, o, "images", ct_str_arr_to_json(doc, it->images, it->image_count));
    }
    if (it->audio_count > 0) {
        yyjson_mut_obj_add_val(doc, o, "audio", ct_str_arr_to_json(doc, it->audio, it->audio_count));
    }
    ct_add_str_opt(doc, o, "agentPath", it->agent_path);
    ct_add_str_opt(doc, o, "agentId", it->agent_id);
    ct_add_str_opt(doc, o, "agentKind", it->agent_kind);
    return o;
}

yyjson_mut_val *ct_turn_to_json(yyjson_mut_doc *doc, const CtTurn *t) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, o, "key", t->key ? t->key : "");
    if (t->has_diff) yyjson_mut_obj_add_bool(doc, o, "hasDiff", true);
    ct_add_str_opt(doc, o, "turnId", t->turn_id);
    ct_add_str_opt(doc, o, "status", t->status);
    if (t->started_at != 0) yyjson_mut_obj_add_sint(doc, o, "startedAt", t->started_at);
    if (t->duration_ms != 0) yyjson_mut_obj_add_sint(doc, o, "durationMs", t->duration_ms);
    ct_add_str_opt(doc, o, "error", t->error);
    yyjson_mut_val *items = yyjson_mut_arr(doc);
    for (size_t i = 0; i < t->item_count; i++) {
        yyjson_mut_arr_append(items, ct_item_to_json(doc, &t->items[i]));
    }
    yyjson_mut_obj_add_val(doc, o, "items", items);
    return o;
}

yyjson_mut_val *ct_turns_to_json(yyjson_mut_doc *doc, const CtTurn *turns, size_t count) {
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < count; i++) {
        yyjson_mut_arr_append(arr, ct_turn_to_json(doc, &turns[i]));
    }
    return arr;
}

/* Public testable entrypoint declared in include/types.h */
char *claude_transcript_parse_file_json(const char *path, int window_turns, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!path || !path[0]) return NULL;
    if (window_turns <= 0) window_turns = 15;
    const char *home = getenv("HOME");
    CtTranscript *tr = ct_read_file(path, window_turns, 4 * 1024 * 1024, false, home ? home : "");
    if (!tr) return NULL;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        ct_free(tr);
        return NULL;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_val(doc, root, "meta", ct_meta_to_json(doc, &tr->meta));
    yyjson_mut_obj_add_val(doc, root, "turns", ct_turns_to_json(doc, tr->turns, tr->turn_count));
    if (tr->first && tr->first[0]) yyjson_mut_obj_add_strcpy(doc, root, "first", tr->first);
    if (tr->parent_id && tr->parent_id[0]) yyjson_mut_obj_add_strcpy(doc, root, "parentId", tr->parent_id);
    yyjson_mut_obj_add_bool(doc, root, "more", tr->more);

    char *out = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    ct_free(tr);
    return out;
}

/* --- Subagent work index (claude_work_index.go parity) --- */

static const char *ct_work_state(const char *s) {
    if (!s) return "saved";
    if (strcmp(s, "completed") == 0 || strcmp(s, "success") == 0) return "completed";
    if (strcmp(s, "failed") == 0 || strcmp(s, "error") == 0) return "failed";
    if (strcmp(s, "killed") == 0 || strcmp(s, "stopped") == 0 ||
        strcmp(s, "cancelled") == 0 || strcmp(s, "interrupted") == 0) {
        return "stopped";
    }
    if (strcmp(s, "running") == 0 || strcmp(s, "async_launched") == 0 ||
        strcmp(s, "in_progress") == 0) {
        return "running";
    }
    if (strcmp(s, "pending") == 0 || strcmp(s, "queued") == 0) return "queued";
    return "saved";
}

static bool ct_valid_org_id(const char *id) {
    if (!id || !id[0]) return false;
    size_t len = strlen(id);
    if (len > 256) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)id[i];
        if (c < 33 || c == '/' || c == '\\' || c == 127) return false;
    }
    return true;
}

void ct_work_ref_free(CtWorkRef *r) {
    if (!r) return;
    free(r->id);
    free(r->tool_id);
    free(r->title);
    free(r->kind);
    free(r->state);
    free(r->output);
    free(r->directory);
    memset(r, 0, sizeof(*r));
}

static void ct_work_ref_copy(CtWorkRef *dst, const CtWorkRef *src) {
    ct_work_ref_free(dst);
    dst->id = ct_strdup(src->id);
    dst->tool_id = ct_strdup(src->tool_id);
    dst->title = ct_strdup(src->title);
    dst->kind = ct_strdup(src->kind);
    dst->state = ct_strdup(src->state);
    dst->output = ct_strdup(src->output);
    dst->directory = ct_strdup(src->directory);
    dst->at = src->at;
}

static CtWorkRef *ct_work_vec_find(CtWorkRef *arr, size_t count, const char *key, bool by_tool) {
    if (!key || !key[0]) return NULL;
    for (size_t i = 0; i < count; i++) {
        const char *f = by_tool ? arr[i].tool_id : arr[i].id;
        if (f && strcmp(f, key) == 0) return &arr[i];
    }
    return NULL;
}

static void ct_work_vec_put(CtWorkRef **arr, size_t *count, size_t *cap,
                            const CtWorkRef *val, bool by_tool) {
    const char *key = by_tool ? val->tool_id : val->id;
    CtWorkRef *existing = ct_work_vec_find(*arr, *count, key, by_tool);
    if (existing) {
        ct_work_ref_copy(existing, val);
        return;
    }
    if (*count >= *cap) {
        size_t ncap = *cap ? *cap * 2 : 16;
        CtWorkRef *na = (CtWorkRef *)realloc(*arr, ncap * sizeof(CtWorkRef));
        if (!na) return;
        *arr = na;
        *cap = ncap;
    }
    memset(&(*arr)[*count], 0, sizeof(CtWorkRef));
    ct_work_ref_copy(&(*arr)[*count], val);
    (*count)++;
}

static void ct_work_vec_del_tool(CtWorkRef *arr, size_t *count, const char *tool_id) {
    for (size_t i = 0; i < *count; i++) {
        if (arr[i].tool_id && strcmp(arr[i].tool_id, tool_id) == 0) {
            ct_work_ref_free(&arr[i]);
            if (i + 1 < *count) arr[i] = arr[*count - 1];
            (*count)--;
            return;
        }
    }
}

void ct_work_index_free(CtWorkIndex *idx) {
    if (!idx) return;
    for (size_t i = 0; i < idx->ref_count; i++) ct_work_ref_free(&idx->refs[i]);
    free(idx->refs);
    for (size_t i = 0; i < idx->tool_count; i++) ct_work_ref_free(&idx->tools[i]);
    free(idx->tools);
    memset(idx, 0, sizeof(*idx));
}

static bool ct_extract_xml_tag(const char *s, size_t slen, const char *tag, char *out, size_t cap) {
    char open_tag[48];
    char close_tag[48];
    int olen = snprintf(open_tag, sizeof(open_tag), "<%s>", tag);
    int clen = snprintf(close_tag, sizeof(close_tag), "</%s>", tag);
    if (olen <= 0 || clen <= 0) return false;
    const char *p = (const char *)memmem(s, slen, open_tag, (size_t)olen);
    if (!p) return false;
    p += olen;
    size_t rem = slen - (size_t)(p - s);
    const char *e = (const char *)memmem(p, rem, close_tag, (size_t)clen);
    if (!e) return false;
    size_t vlen = (size_t)(e - p);
    if (vlen >= cap) vlen = cap - 1;
    memcpy(out, p, vlen);
    out[vlen] = '\0';
    return true;
}

static void ct_work_index_apply(CtWorkIndex *idx, yyjson_val *r) {
    yyjson_val *msg = yyjson_obj_get(r, "message");
    yyjson_val *content = (msg && yyjson_is_obj(msg)) ? yyjson_obj_get(msg, "content") : NULL;
    if (content && yyjson_is_arr(content)) {
        yyjson_val *tur = yyjson_obj_get(r, "toolUseResult");
        size_t i, max_i;
        yyjson_val *b;
        yyjson_arr_foreach(content, i, max_i, b) {
            if (!yyjson_is_obj(b)) continue;
            const char *bt = ct_jstr(b, "type");
            if (strcmp(bt, "tool_use") == 0) {
                const char *name = ct_jstr(b, "name");
                yyjson_val *inp = yyjson_obj_get(b, "input");
                CtWorkRef ref = {0};
                if (strcmp(name, "Agent") == 0 || strcmp(name, "Task") == 0) {
                    ref.kind = ct_strdup("agent");
                    ref.title = ct_clip_plain(ct_jstr(inp, "description"), 240);
                } else if (strcmp(name, "Bash") == 0) {
                    ref.kind = ct_strdup("command");
                    ref.title = ct_clip_plain(ct_jstr(inp, "command"), 240);
                } else {
                    continue;
                }
                ref.tool_id = ct_strdup(ct_jstr(b, "id"));
                ct_work_vec_put(&idx->tools, &idx->tool_count, &idx->tool_cap, &ref, true);
                ct_work_ref_free(&ref);
            } else if (strcmp(bt, "tool_result") == 0) {
                const char *tool = ct_jstr(b, "tool_use_id");
                CtWorkRef ref = {0};
                CtWorkRef *found = ct_work_vec_find(idx->tools, idx->tool_count, tool, true);
                if (found) {
                    ct_work_ref_copy(&ref, found);
                    ct_work_vec_del_tool(idx->tools, &idx->tool_count, tool);
                }
                const char *aid = ct_jstr(tur, "agentId");
                if (aid[0]) {
                    ct_set_str(&ref.id, aid);
                    ct_set_str(&ref.kind, "agent");
                }
                const char *bgid = ct_jstr(tur, "backgroundTaskId");
                if (bgid[0]) {
                    ct_set_str(&ref.id, bgid);
                    ct_set_str(&ref.kind, "command");
                }
                const char *tid = ct_jstr(tur, "taskId");
                const char *ttype = ct_jstr(tur, "taskType");
                if (tid[0] && (strcmp(ttype, "workflow") == 0 || strcmp(ttype, "local_workflow") == 0)) {
                    ct_set_str(&ref.id, tid);
                    ct_set_str(&ref.kind, "workflow");
                    ct_set_str(&ref.directory, ct_jstr(tur, "transcriptDir"));
                }
                if (ref.id && ref.id[0]) {
                    ref.at = ct_parse_time_ms(ct_jstr(r, "timestamp"));
                    ct_set_str(&ref.tool_id, tool);
                    ct_set_str(&ref.output, ct_jstr(tur, "outputFile"));
                    const char *st = ct_work_state(ct_jstr(tur, "status"));
                    if (strcmp(st, "saved") == 0) st = "running";
                    ct_set_str(&ref.state, st);
                    const char *desc = ct_jstr(tur, "description");
                    if (desc[0]) {
                        free(ref.title);
                        ref.title = ct_clip_plain(desc, 240);
                    } else if (!ref.title || !ref.title[0]) {
                        const char *sum = ct_jstr(tur, "summary");
                        if (sum[0]) {
                            free(ref.title);
                            ref.title = ct_clip_plain(sum, 240);
                        }
                    }
                    if (ct_jbool(b, "is_error")) ct_set_str(&ref.state, "failed");
                    ct_work_vec_put(&idx->refs, &idx->ref_count, &idx->ref_cap, &ref, false);
                }
                ct_work_ref_free(&ref);

                yyjson_val *task = tur ? yyjson_obj_get(tur, "task") : NULL;
                const char *ntid = ct_jstr(task, "task_id");
                const char *nst = ct_jstr(task, "status");
                if (ntid[0] && nst[0]) {
                    CtWorkRef *old = ct_work_vec_find(idx->refs, idx->ref_count, ntid, false);
                    if (old) ct_set_str(&old->state, ct_work_state(nst));
                }
            }
        }
    }

    const char *rt = ct_jstr(r, "type");
    if (strcmp(rt, "user") != 0 && strcmp(rt, "attachment") != 0 && strcmp(rt, "system") != 0) {
        return;
    }
    yyjson_val *att = yyjson_obj_get(r, "attachment");
    char *t1 = ct_claude_text(content);
    char *t2 = ct_claude_text(att ? yyjson_obj_get(att, "prompt") : NULL);
    char *t3 = ct_claude_text(att ? yyjson_obj_get(att, "content") : NULL);
    char *t4 = ct_claude_text(yyjson_obj_get(r, "rendered"));
    StrBuf combined;
    strbuf_init(&combined);
    strbuf_append_str(&combined, t1);
    strbuf_append_str(&combined, "\n");
    strbuf_append_str(&combined, t2);
    strbuf_append_str(&combined, "\n");
    strbuf_append_str(&combined, t3);
    strbuf_append_str(&combined, "\n");
    strbuf_append_str(&combined, t4);
    free(t1);
    free(t2);
    free(t3);
    free(t4);

    if (combined.data && combined.len > 0) {
        const char *cur = combined.data;
        const char *end = combined.data + combined.len;
        while (cur < end) {
            const char *open_n = (const char *)memmem(cur, (size_t)(end - cur), "<task-notification>", 19);
            if (!open_n) break;
            const char *body = open_n + 19;
            const char *close_n = (const char *)memmem(body, (size_t)(end - body), "</task-notification>", 20);
            if (!close_n) break;
            size_t blen = (size_t)(close_n - body);
            char tid[256] = {0};
            if (ct_extract_xml_tag(body, blen, "task-id", tid, sizeof(tid)) && ct_valid_org_id(tid)) {
                char tuid[256] = {0}, ofile[512] = {0}, st[64] = {0}, sum[512] = {0};
                (void)ct_extract_xml_tag(body, blen, "tool-use-id", tuid, sizeof(tuid));
                (void)ct_extract_xml_tag(body, blen, "output-file", ofile, sizeof(ofile));
                (void)ct_extract_xml_tag(body, blen, "status", st, sizeof(st));
                (void)ct_extract_xml_tag(body, blen, "summary", sum, sizeof(sum));
                CtWorkRef ref = {0};
                CtWorkRef *prev = ct_work_vec_find(idx->refs, idx->ref_count, tid, false);
                if (prev) ct_work_ref_copy(&ref, prev);
                ct_set_str(&ref.id, tid);
                if (!ref.kind || !ref.kind[0]) ct_set_str(&ref.kind, "agent");
                if ((!ref.tool_id || !ref.tool_id[0]) && tuid[0]) ct_set_str(&ref.tool_id, tuid);
                if (st[0]) ct_set_str(&ref.state, ct_work_state(st));
                if (ofile[0]) ct_set_str(&ref.output, ofile);
                if ((!ref.title || !ref.title[0]) && sum[0]) {
                    free(ref.title);
                    ref.title = ct_clip_plain(sum, 240);
                }
                ct_work_vec_put(&idx->refs, &idx->ref_count, &idx->ref_cap, &ref, false);
                ct_work_ref_free(&ref);
            }
            cur = close_n + 20;
        }
    }
    strbuf_free(&combined);
}

static bool ct_checkpoint_sha256(int fd, int64_t end_off, uint8_t out[32]) {
    int64_t start = end_off - 128;
    if (start < 0) start = 0;
    size_t want = (size_t)(end_off - start);
    uint8_t buf[128];
    if (want > 0) {
        ssize_t n = pread(fd, buf, want, (off_t)start);
        if (n < 0 || (size_t)n != want) return false;
    }
    unsigned int dlen = 0;
    return EVP_Digest(buf, want, out, &dlen, EVP_sha256(), NULL) == 1 && dlen == 32;
}

bool ct_work_index_scan(CtWorkIndex *idx, const char *path) {
    if (!idx || !path || !path[0]) return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return false;
    }

    uint8_t cur_cp[32];
    bool cp_ok = idx->has_file && ct_checkpoint_sha256(fd, idx->offset, cur_cp);
    bool same = idx->has_file && cp_ok &&
                memcmp(cur_cp, idx->checkpoint, 32) == 0 &&
                idx->dev == st.st_dev && idx->ino == st.st_ino &&
                (int64_t)st.st_size >= idx->size &&
                ((int64_t)st.st_size > idx->size ||
                 (idx->mtime_sec == STAT_MTIME_SEC(st) &&
                  idx->mtime_nsec == STAT_MTIME_NSEC(st)));
    if (!same) {
        for (size_t i = 0; i < idx->ref_count; i++) ct_work_ref_free(&idx->refs[i]);
        idx->ref_count = 0;
        for (size_t i = 0; i < idx->tool_count; i++) ct_work_ref_free(&idx->tools[i]);
        idx->tool_count = 0;
        idx->offset = 0;
    }

    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    bool is_agent_file = (strncmp(base, "agent-", 6) == 0);

    if ((int64_t)st.st_size > idx->offset) {
        if (lseek(fd, (off_t)idx->offset, SEEK_SET) >= 0) {
            char *rbuf = (char *)malloc(65536);
            StrBuf lbuf;
            strbuf_init(&lbuf);
            bool oversized = false;
            int64_t limit = (int64_t)st.st_size;
            int64_t read_pos = idx->offset;
            while (rbuf && read_pos < limit) {
                size_t want = 65536;
                if ((int64_t)want > limit - read_pos) want = (size_t)(limit - read_pos);
                ssize_t n = read(fd, rbuf, want);
                if (n <= 0) break;
                read_pos += n;
                size_t pos = 0;
                size_t total = (size_t)n;
                while (pos < total) {
                    const char *chunk = rbuf + pos;
                    size_t rem = total - pos;
                    const char *nl = (const char *)memchr(chunk, '\n', rem);
                    size_t seg = nl ? (size_t)(nl - chunk) : rem;
                    if (!oversized) {
                        if (lbuf.len + seg > CT_MAX_LINE_BYTES) {
                            oversized = true;
                            lbuf.len = 0;
                        } else if (!strbuf_append(&lbuf, chunk, seg)) {
                            oversized = true;
                            lbuf.len = 0;
                        }
                    }
                    if (nl) {
                        idx->offset += (int64_t)(lbuf.len + 1);
                        if (!oversized && lbuf.len > 2 &&
                            (memmem(lbuf.data, lbuf.len, "tool_use", 8) != NULL ||
                             memmem(lbuf.data, lbuf.len, "tool_result", 11) != NULL ||
                             memmem(lbuf.data, lbuf.len, "task-notification", 17) != NULL)) {
                            yyjson_doc *doc = yyjson_read(lbuf.data, lbuf.len, 0);
                            if (doc) {
                                yyjson_val *root = yyjson_doc_get_root(doc);
                                if (root && yyjson_is_obj(root) &&
                                    (!ct_jbool(root, "isSidechain") || is_agent_file)) {
                                    ct_work_index_apply(idx, root);
                                }
                                yyjson_doc_free(doc);
                            }
                        }
                        lbuf.len = 0;
                        oversized = false;
                        pos += seg + 1;
                    } else {
                        pos = total;
                    }
                }
            }
            strbuf_free(&lbuf);
            free(rbuf);
        }
    }

    idx->dev = st.st_dev;
    idx->ino = st.st_ino;
    idx->size = (int64_t)st.st_size;
    idx->mtime_sec = STAT_MTIME_SEC(st);
    idx->mtime_nsec = STAT_MTIME_NSEC(st);
    idx->has_file = ct_checkpoint_sha256(fd, idx->offset, idx->checkpoint);
    close(fd);
    return true;
}

void ct_work_summary_free(CtWorkSummary *s) {
    if (!s) return;
    free(s->activity);
    free(s->model);
    memset(s, 0, sizeof(*s));
}

bool ct_work_summary_read(const char *path, CtWorkSummary *out) {
    memset(out, 0, sizeof(*out));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return false;
    }
    int64_t start = (int64_t)st.st_size - 65536;
    if (start < 0) start = 0;
    size_t want = (size_t)((int64_t)st.st_size - start);
    char *buf = (char *)malloc(want + 1);
    if (!buf) {
        close(fd);
        return false;
    }
    ssize_t n = pread(fd, buf, want, (off_t)start);
    close(fd);
    if (n <= 0) {
        free(buf);
        return true;
    }
    size_t pos = 0;
    size_t total = (size_t)n;
    while (pos < total) {
        const char *nl = (const char *)memchr(buf + pos, '\n', total - pos);
        size_t len = nl ? (size_t)(nl - (buf + pos)) : (total - pos);
        if (len > 2) {
            yyjson_doc *doc = yyjson_read(buf + pos, len, 0);
            if (doc) {
                yyjson_val *r = yyjson_doc_get_root(doc);
                yyjson_val *msg = r ? yyjson_obj_get(r, "message") : NULL;
                const char *rt = ct_jstr(r, "type");
                if (strcmp(rt, "user") == 0) {
                    char *txt = ct_claude_text(msg ? yyjson_obj_get(msg, "content") : NULL);
                    if (txt && txt[0]) out->finished = false;
                    free(txt);
                } else if (strcmp(rt, "assistant") == 0 && msg && yyjson_is_obj(msg)) {
                    out->finished = (strcmp(ct_jstr(msg, "stop_reason"), "end_turn") == 0);
                    const char *m = ct_jstr(msg, "model");
                    if (m[0]) ct_set_str(&out->model, m);
                    yyjson_val *content = yyjson_obj_get(msg, "content");
                    if (content && yyjson_is_arr(content)) {
                        size_t bi, bmax;
                        yyjson_val *blk;
                        yyjson_arr_foreach(content, bi, bmax, blk) {
                            const char *bt = ct_jstr(blk, "type");
                            if (strcmp(bt, "text") == 0) {
                                free(out->activity);
                                out->activity = ct_clip_plain(ct_jstr(blk, "text"), 180);
                            } else if (strcmp(bt, "thinking") == 0) {
                                ct_set_str(&out->activity, "Thinking");
                            } else if (strcmp(bt, "tool_use") == 0) {
                                yyjson_val *inp = yyjson_obj_get(blk, "input");
                                const char *act = ct_jstr(inp, "description");
                                if (!act[0]) act = ct_jstr(inp, "command");
                                if (!act[0]) act = ct_jstr(blk, "name");
                                free(out->activity);
                                out->activity = ct_clip_plain(act, 180);
                            }
                        }
                    }
                }
                yyjson_doc_free(doc);
            }
        }
        if (!nl) break;
        pos = (size_t)(nl - buf) + 1;
    }
    free(buf);
    return true;
}

/* --- Two-pass streaming Claude transcript fork (claude_session_controls.go parity) --- */

typedef struct ForkNode {
    char *old_uuid;
    char *new_uuid;
    char *parent_uuid;
    bool is_progress;
} ForkNode;

static bool ct_fork_type_ok(const char *t) {
    return strcmp(t, "user") == 0 || strcmp(t, "assistant") == 0 ||
           strcmp(t, "attachment") == 0 || strcmp(t, "system") == 0 ||
           strcmp(t, "progress") == 0;
}

static ForkNode *ct_fork_find(ForkNode *nodes, size_t count, const char *old_uuid) {
    if (!old_uuid || !old_uuid[0]) return NULL;
    for (size_t i = 0; i < count; i++) {
        if (strcmp(nodes[i].old_uuid, old_uuid) == 0) return &nodes[i];
    }
    return NULL;
}

static void ct_format_utc_now(char out[40]) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm gmt;
    gmtime_r(&ts.tv_sec, &gmt);
    snprintf(out, 40, "%04d-%02d-%02dT%02d:%02d:%02d.%09ldZ",
             gmt.tm_year + 1900, gmt.tm_mon + 1, gmt.tm_mday,
             gmt.tm_hour, gmt.tm_min, gmt.tm_sec, ts.tv_nsec);
}

static bool ct_write_all_fd(int fd, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    size_t written = 0;
    while (written < len) {
        ssize_t w = write(fd, p + written, len - written);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        written += (size_t)w;
    }
    return true;
}

static bool ct_record_starts_user_turn(yyjson_val *r, const char **out_turn_key) {
    if (out_turn_key) *out_turn_key = "";
    if (!r || !yyjson_is_obj(r)) return false;
    if (strcmp(ct_jstr(r, "type"), "user") != 0) return false;
    if (ct_jbool(r, "isMeta") || ct_jbool(r, "isSidechain")) return false;
    yyjson_val *msg = yyjson_obj_get(r, "message");
    yyjson_val *content = (msg && yyjson_is_obj(msg)) ? yyjson_obj_get(msg, "content") : NULL;
    char *text = ct_claude_text(content);
    bool has_text = (text && text[0] != '\0');
    free(text);
    bool has_media = false;
    if (!has_text && content && yyjson_is_arr(content)) {
        size_t idx, max_i;
        yyjson_val *b;
        yyjson_arr_foreach(content, idx, max_i, b) {
            const char *bt = ct_jstr(b, "type");
            if (ct_str_contains_ci(bt, "image") || ct_str_contains_ci(bt, "audio")) {
                has_media = true;
                break;
            }
        }
    }
    if (!has_text && !has_media) return false;
    const char *key = ct_jstr(r, "uuid");
    if (!key[0]) key = ct_jstr(r, "promptId");
    if (out_turn_key) *out_turn_key = key;
    return key[0] != '\0';
}

bool ct_fork_file_at(const char *path, const char *source_id, const char *title,
                     const char *up_to_turn_key,
                     char out_child[37], char *err_buf, size_t err_cap) {
    struct stat before;
    if (lstat(path, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size == 0) {
        snprintf(err_buf, err_cap, "Chat transcript is unavailable");
        return false;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err_buf, err_cap, "Chat transcript is unavailable");
        return false;
    }
    struct stat opened;
    if (fstat(fd, &opened) != 0 || opened.st_dev != before.st_dev || opened.st_ino != before.st_ino) {
        close(fd);
        snprintf(err_buf, err_cap, "Chat transcript changed. Try again");
        return false;
    }

    int64_t limit = (int64_t)opened.st_size;
    ForkNode *nodes = NULL;
    size_t node_count = 0, node_cap = 0;
    char last_uuid[128] = {0};
    size_t messages = 0;
    bool has_target_turn = (up_to_turn_key && up_to_turn_key[0] != '\0');
    bool seen_target_turn = false;
    bool hit_cut = false;
    size_t line_idx = 0;
    size_t cut_line = SIZE_MAX;

    /* Pass 1: collect UUID graph (stopping before the next user turn when up_to_turn_key is set) */
    char *rbuf = (char *)malloc(65536);
    StrBuf lbuf;
    strbuf_init(&lbuf);
    int64_t pos_file = 0;
    while (!hit_cut && rbuf && pos_file < limit) {
        size_t want = 65536;
        if ((int64_t)want > limit - pos_file) want = (size_t)(limit - pos_file);
        ssize_t n = read(fd, rbuf, want);
        if (n <= 0) break;
        pos_file += n;
        size_t pos = 0;
        while (!hit_cut && pos < (size_t)n) {
            const char *nl = (const char *)memchr(rbuf + pos, '\n', (size_t)n - pos);
            size_t seg = nl ? (size_t)(nl - (rbuf + pos)) : ((size_t)n - pos);
            if (lbuf.len + seg <= CT_MAX_LINE_BYTES) strbuf_append(&lbuf, rbuf + pos, seg);
            if (nl) {
                size_t cur_line = line_idx++;
                if (lbuf.len > 2) {
                    yyjson_doc *doc = yyjson_read(lbuf.data, lbuf.len, 0);
                    if (doc) {
                        yyjson_val *r = yyjson_doc_get_root(doc);
                        if (has_target_turn) {
                            const char *tkey = "";
                            if (ct_record_starts_user_turn(r, &tkey)) {
                                if (seen_target_turn) {
                                    cut_line = cur_line;
                                    hit_cut = true;
                                } else if (strcmp(tkey, up_to_turn_key) == 0) {
                                    seen_target_turn = true;
                                }
                            }
                        }
                        if (!hit_cut) {
                            const char *rt = ct_jstr(r, "type");
                            const char *uid = ct_jstr(r, "uuid");
                            if (ct_fork_type_ok(rt) && uid[0] && !ct_jbool(r, "isSidechain")) {
                                ForkNode *fn = ct_fork_find(nodes, node_count, uid);
                                if (!fn) {
                                    if (node_count >= node_cap) {
                                        size_t ncap = node_cap ? node_cap * 2 : 64;
                                        ForkNode *nn = (ForkNode *)realloc(nodes, ncap * sizeof(ForkNode));
                                        if (nn) {
                                            nodes = nn;
                                            node_cap = ncap;
                                        }
                                    }
                                    if (node_count < node_cap) {
                                        fn = &nodes[node_count++];
                                        memset(fn, 0, sizeof(*fn));
                                        fn->old_uuid = ct_strdup(uid);
                                        char nu[37];
                                        random_uuid(nu);
                                        fn->new_uuid = ct_strdup(nu);
                                    }
                                }
                                if (fn) {
                                    ct_set_str(&fn->parent_uuid, ct_jstr(r, "parentUuid"));
                                    fn->is_progress = (strcmp(rt, "progress") == 0);
                                }
                                if (strcmp(rt, "progress") != 0) {
                                    snprintf(last_uuid, sizeof(last_uuid), "%s", uid);
                                    messages++;
                                }
                            }
                        }
                        yyjson_doc_free(doc);
                    }
                }
                lbuf.len = 0;
                pos += seg + 1;
            } else {
                pos = (size_t)n;
            }
        }
    }

    if (messages == 0) {
        snprintf(err_buf, err_cap, "This chat has no messages to fork");
        for (size_t i = 0; i < node_count; i++) {
            free(nodes[i].old_uuid);
            free(nodes[i].new_uuid);
            free(nodes[i].parent_uuid);
        }
        free(nodes);
        strbuf_free(&lbuf);
        free(rbuf);
        close(fd);
        return false;
    }

    random_uuid(out_child);
    char dir[PATH_MAX];
    const char *slash = strrchr(path, '/');
#ifdef _WIN32
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
    if (slash) {
        size_t dlen = (size_t)(slash - path);
        if (dlen >= sizeof(dir)) dlen = sizeof(dir) - 1;
        memcpy(dir, path, dlen);
        dir[dlen] = '\0';
    } else {
        snprintf(dir, sizeof(dir), ".");
    }

    char tmp_path[PATH_MAX];
    snprintf(tmp_path, sizeof(tmp_path), "%s/.fastcontrol-fork-XXXXXX", dir);
    int out_fd = mkstemp(tmp_path);
    if (out_fd < 0) {
        snprintf(err_buf, err_cap, "Could not create forked transcript");
        for (size_t i = 0; i < node_count; i++) {
            free(nodes[i].old_uuid);
            free(nodes[i].new_uuid);
            free(nodes[i].parent_uuid);
        }
        free(nodes);
        strbuf_free(&lbuf);
        free(rbuf);
        close(fd);
        return false;
    }
    (void)fcntl(out_fd, F_SETFD, FD_CLOEXEC);
    (void)fchmod(out_fd, 0600);

    char now_str[40];
    ct_format_utc_now(now_str);

    /* Pass 2: rewrite rows with fresh UUIDs and parent links (stopping at cut_line) */
    (void)lseek(fd, 0, SEEK_SET);
    lbuf.len = 0;
    pos_file = 0;
    line_idx = 0;
    bool write_ok = true;
    while (write_ok && rbuf && pos_file < limit && line_idx < cut_line) {
        size_t want = 65536;
        if ((int64_t)want > limit - pos_file) want = (size_t)(limit - pos_file);
        ssize_t n = read(fd, rbuf, want);
        if (n <= 0) break;
        pos_file += n;
        size_t pos = 0;
        while (write_ok && pos < (size_t)n && line_idx < cut_line) {
            const char *nl = (const char *)memchr(rbuf + pos, '\n', (size_t)n - pos);
            size_t seg = nl ? (size_t)(nl - (rbuf + pos)) : ((size_t)n - pos);
            if (lbuf.len + seg <= CT_MAX_LINE_BYTES) strbuf_append(&lbuf, rbuf + pos, seg);
            if (nl) {
                line_idx++;
                if (lbuf.len > 2) {
                    yyjson_doc *idoc = yyjson_read(lbuf.data, lbuf.len, 0);
                    if (idoc) {
                        yyjson_val *r = yyjson_doc_get_root(idoc);
                        const char *rt = ct_jstr(r, "type");
                        const char *uid = ct_jstr(r, "uuid");
                        ForkNode *fn = ct_fork_find(nodes, node_count, uid);
                        if (fn && ct_fork_type_ok(rt) && strcmp(rt, "progress") != 0 &&
                            !ct_jbool(r, "isSidechain")) {
                            const char *resolved_parent = NULL;
                            const char *cur_p = fn->parent_uuid;
                            for (int hops = 0; hops < 64 && cur_p && cur_p[0]; hops++) {
                                ForkNode *pn = ct_fork_find(nodes, node_count, cur_p);
                                if (!pn) break;
                                if (!pn->is_progress) {
                                    resolved_parent = pn->new_uuid;
                                    break;
                                }
                                cur_p = pn->parent_uuid;
                            }
                            const char *orig_logical = ct_jstr(r, "logicalParentUuid");
                            ForkNode *lfn = ct_fork_find(nodes, node_count, orig_logical);

                            yyjson_mut_doc *mdoc = yyjson_doc_mut_copy(idoc, NULL);
                            if (mdoc) {
                                yyjson_mut_val *mroot = yyjson_mut_doc_get_root(mdoc);
                                yyjson_mut_obj_remove_key(mroot, "teamName");
                                yyjson_mut_obj_remove_key(mroot, "agentName");
                                yyjson_mut_obj_remove_key(mroot, "slug");
                                yyjson_mut_obj_remove_key(mroot, "sourceToolAssistantUUID");
                                yyjson_mut_obj_put(mroot, yyjson_mut_str(mdoc, "uuid"),
                                                   yyjson_mut_strcpy(mdoc, fn->new_uuid));
                                yyjson_mut_obj_put(mroot, yyjson_mut_str(mdoc, "sessionId"),
                                                   yyjson_mut_strcpy(mdoc, out_child));
                                yyjson_mut_obj_put(mroot, yyjson_mut_str(mdoc, "isSidechain"),
                                                   yyjson_mut_bool(mdoc, false));
                                yyjson_mut_obj_put(mroot, yyjson_mut_str(mdoc, "parentUuid"),
                                                   resolved_parent ? yyjson_mut_strcpy(mdoc, resolved_parent)
                                                                   : yyjson_mut_null(mdoc));
                                yyjson_mut_obj_put(mroot, yyjson_mut_str(mdoc, "logicalParentUuid"),
                                                   lfn ? yyjson_mut_strcpy(mdoc, lfn->new_uuid)
                                                       : yyjson_mut_null(mdoc));
                                yyjson_mut_val *ff = yyjson_mut_obj(mdoc);
                                yyjson_mut_obj_add_strcpy(mdoc, ff, "sessionId", source_id);
                                yyjson_mut_obj_add_strcpy(mdoc, ff, "messageUuid", uid);
                                yyjson_mut_obj_put(mroot, yyjson_mut_str(mdoc, "forkedFrom"), ff);
                                if (strcmp(uid, last_uuid) == 0) {
                                    yyjson_mut_obj_put(mroot, yyjson_mut_str(mdoc, "timestamp"),
                                                       yyjson_mut_strcpy(mdoc, now_str));
                                }
                                size_t jlen = 0;
                                char *jstr = yyjson_mut_to_str(mdoc, &jlen);
                                if (jstr) {
                                    write_ok = ct_write_all_fd(out_fd, jstr, jlen) &&
                                               ct_write_all_fd(out_fd, "\n", 1);
                                    free(jstr);
                                }
                                yyjson_mut_doc_free(mdoc);
                            }
                        }
                        yyjson_doc_free(idoc);
                    }
                }
                lbuf.len = 0;
                pos += seg + 1;
            } else {
                pos = (size_t)n;
            }
        }
    }

    /* Append custom-title record */
    if (write_ok) {
        yyjson_mut_doc *tdoc = yyjson_mut_doc_new(NULL);
        if (tdoc) {
            yyjson_mut_val *tr_obj = yyjson_mut_obj(tdoc);
            yyjson_mut_doc_set_root(tdoc, tr_obj);
            char tuuid[37];
            random_uuid(tuuid);
            yyjson_mut_obj_add_str(tdoc, tr_obj, "type", "custom-title");
            yyjson_mut_obj_add_strcpy(tdoc, tr_obj, "sessionId", out_child);
            yyjson_mut_obj_add_strcpy(tdoc, tr_obj, "customTitle", title ? title : "Chat (fork)");
            yyjson_mut_obj_add_strcpy(tdoc, tr_obj, "uuid", tuuid);
            yyjson_mut_obj_add_strcpy(tdoc, tr_obj, "timestamp", now_str);
            size_t tlen = 0;
            char *tstr = yyjson_mut_to_str(tdoc, &tlen);
            if (tstr) {
                write_ok = ct_write_all_fd(out_fd, tstr, tlen) &&
                           ct_write_all_fd(out_fd, "\n", 1);
                free(tstr);
            }
            yyjson_mut_doc_free(tdoc);
        }
    }

    if (write_ok && fsync(out_fd) != 0) write_ok = false;
    if (close(out_fd) != 0) write_ok = false;
    close(fd);

    for (size_t i = 0; i < node_count; i++) {
        free(nodes[i].old_uuid);
        free(nodes[i].new_uuid);
        free(nodes[i].parent_uuid);
    }
    free(nodes);
    strbuf_free(&lbuf);
    free(rbuf);

    char final_path[PATH_MAX];
    snprintf(final_path, sizeof(final_path), "%s/%s.jsonl", dir, out_child);
#ifdef _WIN32
    if (!write_ok || !MoveFileExA(tmp_path, final_path, 0)) {
        unlink(tmp_path);
        snprintf(err_buf, err_cap, "Could not save forked transcript");
        return false;
    }
#else
    if (!write_ok || link(tmp_path, final_path) != 0) {
        unlink(tmp_path);
        snprintf(err_buf, err_cap, "Could not save forked transcript");
        return false;
    }
    unlink(tmp_path);
#endif
    return true;
}

bool ct_fork_file(const char *path, const char *source_id, const char *title,
                     char out_child[37], char *err_buf, size_t err_cap) {
    return ct_fork_file_at(path, source_id, title, NULL, out_child, err_buf, err_cap);
}
