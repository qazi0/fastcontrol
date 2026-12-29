/*
 * fastcontrol: Shared Utility Helpers
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#include "types.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/rand.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>
#endif

uint64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

int64_t unix_time_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000L);
}

int64_t unix_time_s(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec;
}

void strbuf_init(StrBuf *b) {
    if (!b) {
        return;
    }
    b->data = NULL;
    b->len = 0u;
    b->cap = 0u;
}

bool strbuf_reserve(StrBuf *b, size_t extra) {
    if (!b) {
        return false;
    }
    if (extra > SIZE_MAX - b->len - 1u) {
        return false;
    }
    size_t need = b->len + extra + 1u;
    if (need <= b->cap) {
        return true;
    }
    size_t new_cap = b->cap > 0u ? b->cap : 64u;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2u) {
            new_cap = need;
            break;
        }
        new_cap *= 2u;
    }
    char *grown = (char *)realloc(b->data, new_cap);
    if (!grown) {
        return false;
    }
    if (b->data == NULL) {
        grown[0] = '\0';
    }
    b->data = grown;
    b->cap = new_cap;
    return true;
}

bool strbuf_append(StrBuf *b, const void *src, size_t len) {
    if (!b) {
        return false;
    }
    if (len == 0u) {
        if (b->data == NULL) {
            if (!strbuf_reserve(b, 0u)) {
                return false;
            }
        }
        return true;
    }
    if (!src) {
        return false;
    }
    if (!strbuf_reserve(b, len)) {
        return false;
    }
    memcpy(b->data + b->len, src, len);
    b->len += len;
    b->data[b->len] = '\0';
    return true;
}

bool strbuf_append_str(StrBuf *b, const char *s) {
    if (!b || !s) {
        return false;
    }
    return strbuf_append(b, s, strlen(s));
}

void strbuf_free(StrBuf *b) {
    if (!b) {
        return;
    }
    free(b->data);
    b->data = NULL;
    b->len = 0u;
    b->cap = 0u;
}

bool constant_time_eq(const char *a, size_t alen, const char *b, size_t blen) {
    if (!a || !b) {
        return false;
    }
    if (alen != blen) {
        return false;
    }
    volatile unsigned char diff = 0u;
    for (size_t i = 0u; i < alen; i++) {
        diff = (unsigned char)(diff | ((unsigned char)a[i] ^ (unsigned char)b[i]));
    }
    return diff == 0u;
}

static int hex_digit_val(char ch) {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    return -1;
}

bool url_decode(const char *src, size_t src_len, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0u) {
        return false;
    }
    size_t out_i = 0u;
    for (size_t i = 0u; i < src_len; i++) {
        unsigned char byte_val = (unsigned char)src[i];
        if (byte_val == '%') {
            if (i + 2u >= src_len) {
                dst[0] = '\0';
                return false;
            }
            int hi = hex_digit_val(src[i + 1u]);
            int lo = hex_digit_val(src[i + 2u]);
            if (hi < 0 || lo < 0) {
                dst[0] = '\0';
                return false;
            }
            byte_val = (unsigned char)((hi << 4) | lo);
            if (byte_val == 0u) {
                dst[0] = '\0';
                return false;
            }
            i += 2u;
        } else if (byte_val == '+') {
            byte_val = ' ';
        } else if (byte_val == 0u) {
            break;
        }
        if (out_i + 1u >= dst_cap) {
            dst[0] = '\0';
            return false;
        }
        dst[out_i++] = (char)byte_val;
    }
    dst[out_i] = '\0';
    return true;
}

static bool is_unreserved_url_byte(unsigned char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
        return true;
    }
    return c == '-' || c == '_' || c == '.' || c == '~';
}

bool url_encode(const char *src, char *dst, size_t dst_cap) {
    static const char hex[] = "0123456789ABCDEF";
    if (!src || !dst || dst_cap == 0u) {
        return false;
    }
    size_t out_i = 0u;
    for (size_t i = 0u; src[i] != '\0'; i++) {
        unsigned char c = (unsigned char)src[i];
        if (is_unreserved_url_byte(c)) {
            if (out_i + 1u >= dst_cap) {
                dst[0] = '\0';
                return false;
            }
            dst[out_i++] = (char)c;
        } else {
            if (out_i + 3u >= dst_cap) {
                dst[0] = '\0';
                return false;
            }
            dst[out_i++] = '%';
            dst[out_i++] = hex[(c >> 4) & 0x0fu];
            dst[out_i++] = hex[c & 0x0fu];
        }
    }
    dst[out_i] = '\0';
    return true;
}

bool query_get(const char *query, const char *key, char *out, size_t out_cap) {
    if (!query || !key || key[0] == '\0' || !out || out_cap == 0u) {
        return false;
    }
    out[0] = '\0';
    const char *p = query;
    if (*p == '?') {
        p++;
    }
    while (*p != '\0') {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len > 0u) {
            const char *eq = (const char *)memchr(p, '=', seg_len);
            size_t k_len = eq ? (size_t)(eq - p) : seg_len;
            char dec_key[256];
            if (k_len < sizeof(dec_key) && url_decode(p, k_len, dec_key, sizeof(dec_key))) {
                if (strcmp(dec_key, key) == 0) {
                    if (!eq) {
                        out[0] = '\0';
                        return true;
                    }
                    const char *v_ptr = eq + 1;
                    size_t v_len = seg_len - k_len - 1u;
                    return url_decode(v_ptr, v_len, out, out_cap);
                }
            }
        }
        if (!amp) {
            break;
        }
        p = amp + 1;
    }
    return false;
}

static size_t utf8_valid_seq_len(const uint8_t *p, size_t rem) {
    if (rem == 0u) {
        return 0u;
    }
    uint8_t b0 = p[0];
    if (b0 <= 0x7fu) {
        return 1u;
    }
    if (b0 >= 0xc2u && b0 <= 0xdfu) {
        if (rem >= 2u && (p[1] & 0xc0u) == 0x80u) {
            return 2u;
        }
        return 0u;
    }
    if (b0 == 0xe0u) {
        if (rem >= 3u && p[1] >= 0xa0u && p[1] <= 0xbfu && (p[2] & 0xc0u) == 0x80u) {
            return 3u;
        }
        return 0u;
    }
    if ((b0 >= 0xe1u && b0 <= 0xecu) || (b0 >= 0xeeu && b0 <= 0xefu)) {
        if (rem >= 3u && (p[1] & 0xc0u) == 0x80u && (p[2] & 0xc0u) == 0x80u) {
            return 3u;
        }
        return 0u;
    }
    if (b0 == 0xedu) {
        if (rem >= 3u && p[1] >= 0x80u && p[1] <= 0x9fu && (p[2] & 0xc0u) == 0x80u) {
            return 3u;
        }
        return 0u;
    }
    if (b0 == 0xf0u) {
        if (rem >= 4u && p[1] >= 0x90u && p[1] <= 0xbfu &&
            (p[2] & 0xc0u) == 0x80u && (p[3] & 0xc0u) == 0x80u) {
            return 4u;
        }
        return 0u;
    }
    if (b0 >= 0xf1u && b0 <= 0xf3u) {
        if (rem >= 4u && (p[1] & 0xc0u) == 0x80u &&
            (p[2] & 0xc0u) == 0x80u && (p[3] & 0xc0u) == 0x80u) {
            return 4u;
        }
        return 0u;
    }
    if (b0 == 0xf4u) {
        if (rem >= 4u && p[1] >= 0x80u && p[1] <= 0x8fu &&
            (p[2] & 0xc0u) == 0x80u && (p[3] & 0xc0u) == 0x80u) {
            return 4u;
        }
        return 0u;
    }
    return 0u;
}

static size_t utf8_ill_formed_subpart(const uint8_t *p, size_t rem) {
    if (rem == 0u) {
        return 0u;
    }
    uint8_t b0 = p[0];
    if (b0 >= 0xc2u && b0 <= 0xdfu) {
        return 1u;
    }
    if (b0 == 0xe0u) {
        if (rem >= 2u && p[1] >= 0xa0u && p[1] <= 0xbfu) {
            return 2u;
        }
        return 1u;
    }
    if ((b0 >= 0xe1u && b0 <= 0xecu) || (b0 >= 0xeeu && b0 <= 0xefu)) {
        if (rem >= 2u && (p[1] & 0xc0u) == 0x80u) {
            return 2u;
        }
        return 1u;
    }
    if (b0 == 0xedu) {
        if (rem >= 2u && p[1] >= 0x80u && p[1] <= 0x9fu) {
            return 2u;
        }
        return 1u;
    }
    if (b0 == 0xf0u) {
        if (rem >= 2u && p[1] >= 0x90u && p[1] <= 0xbfu) {
            if (rem >= 3u && (p[2] & 0xc0u) == 0x80u) {
                return 3u;
            }
            return 2u;
        }
        return 1u;
    }
    if (b0 >= 0xf1u && b0 <= 0xf3u) {
        if (rem >= 2u && (p[1] & 0xc0u) == 0x80u) {
            if (rem >= 3u && (p[2] & 0xc0u) == 0x80u) {
                return 3u;
            }
            return 2u;
        }
        return 1u;
    }
    if (b0 == 0xf4u) {
        if (rem >= 2u && p[1] >= 0x80u && p[1] <= 0x8fu) {
            if (rem >= 3u && (p[2] & 0xc0u) == 0x80u) {
                return 3u;
            }
            return 2u;
        }
        return 1u;
    }
    return 1u;
}

char *utf8_sanitize(const char *s, size_t len, size_t *out_len) {
    if (out_len) {
        *out_len = 0u;
    }
    if (!s || len == 0u) {
        char *empty = (char *)malloc(1u);
        if (empty) {
            empty[0] = '\0';
        }
        return empty;
    }

    const uint8_t *bytes = (const uint8_t *)s;
    size_t i = 0u;
    bool all_valid = true;
    while (i < len) {
        size_t seq = utf8_valid_seq_len(bytes + i, len - i);
        if (seq == 0u) {
            all_valid = false;
            break;
        }
        i += seq;
    }

    if (all_valid) {
        char *copy = (char *)malloc(len + 1u);
        if (!copy) {
            return NULL;
        }
        memcpy(copy, s, len);
        copy[len] = '\0';
        if (out_len) {
            *out_len = len;
        }
        return copy;
    }

    StrBuf out;
    strbuf_init(&out);
    if (!strbuf_reserve(&out, len + 16u)) {
        return NULL;
    }
    if (i > 0u && !strbuf_append(&out, bytes, i)) {
        strbuf_free(&out);
        return NULL;
    }

    static const uint8_t fffd[3] = { 0xefu, 0xbfu, 0xbdu };
    while (i < len) {
        size_t seq = utf8_valid_seq_len(bytes + i, len - i);
        if (seq > 0u) {
            if (!strbuf_append(&out, bytes + i, seq)) {
                strbuf_free(&out);
                return NULL;
            }
            i += seq;
        } else {
            if (!strbuf_append(&out, fffd, sizeof(fffd))) {
                strbuf_free(&out);
                return NULL;
            }
            size_t skip = utf8_ill_formed_subpart(bytes + i, len - i);
            i += (skip > 0u ? skip : 1u);
        }
    }

    if (out_len) {
        *out_len = out.len;
    }
    return out.data;
}

#ifndef O_BINARY
#define O_BINARY 0
#endif

bool read_file_bounded(const char *path, size_t max_bytes, uint8_t **out_data, size_t *out_len) {
    if (!path || !out_data || !out_len) {
        return false;
    }
    *out_data = NULL;
    *out_len = 0u;

    int fd = open(path, O_RDONLY | O_CLOEXEC | O_BINARY);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        return false;
    }
    if ((uint64_t)st.st_size > (uint64_t)max_bytes) {
        close(fd);
        return false;
    }

    size_t cap = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(cap + 1u);
    if (!buf) {
        close(fd);
        return false;
    }

    size_t total = 0u;
    for (;;) {
        if (total == cap) {
            uint8_t extra[1024];
            ssize_t n = read(fd, extra, sizeof(extra));
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                free(buf);
                close(fd);
                return false;
            }
            if (n == 0) {
                break;
            }
            if ((size_t)n > max_bytes - total) {
                free(buf);
                close(fd);
                return false;
            }
            size_t new_cap = cap + (size_t)n;
            uint8_t *grown = (uint8_t *)realloc(buf, new_cap + 1u);
            if (!grown) {
                free(buf);
                close(fd);
                return false;
            }
            buf = grown;
            memcpy(buf + total, extra, (size_t)n);
            total += (size_t)n;
            cap = new_cap;
        } else {
            ssize_t n = read(fd, buf + total, cap - total);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                free(buf);
                close(fd);
                return false;
            }
            if (n == 0) {
                break;
            }
            total += (size_t)n;
        }
    }
    close(fd);
    buf[total] = '\0';
    *out_data = buf;
    *out_len = total;
    return true;
}

static bool is_path_sep(char c) {
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

static bool relay_mkdir_p(const char *dir, mode_t mode) {
    if (!dir || dir[0] == '\0') {
        return true;
    }
    char tmp[PATH_MAX];
    size_t len = strlen(dir);
    if (len >= sizeof(tmp)) {
        return false;
    }
    memcpy(tmp, dir, len + 1u);
    while (len > 1u && is_path_sep(tmp[len - 1u])) {
#ifdef _WIN32
        if (len == 3u && tmp[1] == ':') {
            break;
        }
#endif
        tmp[--len] = '\0';
    }
    char *start = tmp + 1;
#ifdef _WIN32
    if (len >= 2u && tmp[1] == ':') {
        if (len == 2u || (len == 3u && is_path_sep(tmp[2]))) {
            return true;
        }
        start = tmp + 3;
    }
#endif
    for (char *p = start; *p != '\0'; p++) {
        if (is_path_sep(*p)) {
            char saved = *p;
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return false;
            }
            *p = saved;
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

bool write_file_atomic(const char *path, const void *data, size_t len, unsigned int mode) {
    if (!path || path[0] == '\0' || (!data && len > 0u)) {
        return false;
    }
    char dir[PATH_MAX];
    const char *slash = strrchr(path, '/');
#ifdef _WIN32
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) {
        slash = bslash;
    }
#endif
    if (slash) {
        size_t dlen = (size_t)(slash - path);
        if (dlen == 0u) {
            dir[0] = '/';
            dir[1] = '\0';
        } else {
            if (dlen >= sizeof(dir)) {
                return false;
            }
            memcpy(dir, path, dlen);
            dir[dlen] = '\0';
        }
        if (!relay_mkdir_p(dir, 0700)) {
            return false;
        }
    } else {
        dir[0] = '.';
        dir[1] = '\0';
    }

    char tmpl[PATH_MAX];
    int n = snprintf(tmpl, sizeof(tmpl), "%s/.fc-tmp-XXXXXX", dir);
    if (n < 0 || (size_t)n >= sizeof(tmpl)) {
        return false;
    }

    int fd = mkstemp(tmpl);
    if (fd < 0) {
        return false;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);

    mode_t target_mode = mode != 0u ? (mode_t)mode : (mode_t)0600;
    if (fchmod(fd, target_mode) != 0) {
        close(fd);
        (void)unlink(tmpl);
        return false;
    }

    const uint8_t *ptr = (const uint8_t *)data;
    size_t written = 0u;
    while (written < len) {
        ssize_t w = write(fd, ptr + written, len - written);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            (void)unlink(tmpl);
            return false;
        }
        written += (size_t)w;
    }

    (void)fsync(fd);
    if (close(fd) != 0) {
        (void)unlink(tmpl);
        return false;
    }
    if (rename(tmpl, path) != 0) {
        (void)unlink(tmpl);
        return false;
    }
    return true;
}

void random_uuid(char out[37]) {
    if (!out) {
        return;
    }
    unsigned char buf[16];
    if (RAND_bytes(buf, (int)sizeof(buf)) != 1) {
#ifdef __APPLE__
        arc4random_buf(buf, sizeof(buf));
#else
        for (size_t i = 0u; i < sizeof(buf); i++) {
            buf[i] = (unsigned char)(rand() & 0xff);
        }
#endif
    }
    buf[6] = (unsigned char)((buf[6] & 0x0fu) | 0x40u);
    buf[8] = (unsigned char)((buf[8] & 0x3fu) | 0x80u);
    (void)snprintf(
        out,
        37u,
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        buf[0], buf[1], buf[2], buf[3],
        buf[4], buf[5],
        buf[6], buf[7],
        buf[8], buf[9],
        buf[10], buf[11], buf[12], buf[13], buf[14], buf[15]
    );
}

char *yyjson_mut_to_str(yyjson_mut_doc *doc, size_t *out_len) {
    if (!doc) {
        if (out_len) {
            *out_len = 0u;
        }
        return NULL;
    }
    size_t len = 0u;
    char *str = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
    if (out_len) {
        *out_len = str ? len : 0u;
    }
    return str;
}
