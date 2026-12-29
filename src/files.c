#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "types.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#ifndef _WIN32
#include <pwd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#define MAX_AUDIO_BYTES (128u * 1024u * 1024u)

static void set_text_error(HttpResponse *resp, int status, const char *msg, const char *extra_hdrs) {
    resp->status = status;
    resp->file_fd = -1;
    resp->file_offset = 0;
    resp->file_len = 0;
    resp->is_streaming_file = false;
    snprintf(resp->content_type, sizeof(resp->content_type), "text/plain; charset=utf-8");
    if (extra_hdrs) {
        snprintf(resp->extra_headers, sizeof(resp->extra_headers), "%s", extra_hdrs);
    } else {
        resp->extra_headers[0] = '\0';
    }
    size_t len = msg ? strlen(msg) : 0;
    uint8_t *buf = (uint8_t *)malloc(len + 2);
    if (buf) {
        if (len > 0) {
            memcpy(buf, msg, len);
        }
        buf[len] = '\n';
        buf[len + 1] = '\0';
        resp->body = buf;
        resp->body_len = len + 1;
        resp->owns_body = true;
    } else {
        resp->body = NULL;
        resp->body_len = 0;
        resp->owns_body = false;
    }
}

static bool files_is_sep(char c) {
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

static bool files_is_abs_path(const char *p) {
    if (!p || p[0] == '\0') {
        return false;
    }
    if (p[0] == '/') {
        return true;
    }
#ifdef _WIN32
    if (isalpha((unsigned char)p[0]) && p[1] == ':' && files_is_sep(p[2])) {
        return true;
    }
#endif
    return false;
}

static bool mkdir_p(const char *path, mode_t mode) {
    if (!path || path[0] == '\0') {
        return false;
    }
    char tmp[1024];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) {
        return false;
    }
    memcpy(tmp, path, len + 1);
    while (len > 1 && files_is_sep(tmp[len - 1])) {
#ifdef _WIN32
        if (len == 3 && tmp[1] == ':') {
            break;
        }
#endif
        tmp[--len] = '\0';
    }
    char *start = tmp + 1;
#ifdef _WIN32
    if (len >= 2 && tmp[1] == ':') {
        if (len == 2 || (len == 3 && files_is_sep(tmp[2]))) {
            return true;
        }
        start = tmp + 3;
    }
#endif
    for (char *p = start; *p != '\0'; p++) {
        if (files_is_sep(*p)) {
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

/* Open non-blocking first to avoid blocking on FIFOs/pipes, verify S_ISREG,
   then clear O_NONBLOCK before returning. */
#ifndef O_BINARY
#define O_BINARY 0
#endif

static int open_regular_file_safe(const char *path, struct stat *out_st, bool *out_not_regular) {
    if (out_not_regular) {
        *out_not_regular = false;
    }
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_BINARY);
    if (fd < 0) {
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return -1;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0) {
        if (out_not_regular) {
            *out_not_regular = true;
        }
        close(fd);
        return -1;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0 && (fl & O_NONBLOCK) != 0) {
        (void)fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    }
    if (out_st) {
        *out_st = st;
    }
    return fd;
}

static const char *detect_image_mime(const uint8_t *b, size_t n) {
    if (!b || n < 3) {
        return NULL;
    }
    if (n >= 8 && b[0] == 0x89 && b[1] == 0x50 && b[2] == 0x4E && b[3] == 0x47 &&
        b[4] == 0x0D && b[5] == 0x0A && b[6] == 0x1A && b[7] == 0x0A) {
        return "image/png";
    }
    if (b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) {
        return "image/jpeg";
    }
    if (n >= 6 && (memcmp(b, "GIF87a", 6) == 0 || memcmp(b, "GIF89a", 6) == 0)) {
        return "image/gif";
    }
    if (n >= 12 && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WEBP", 4) == 0) {
        return "image/webp";
    }
    return NULL;
}

static bool mem_contains(const uint8_t *haystack, size_t hlen, const uint8_t *needle, size_t nlen) {
    if (nlen == 0 || hlen < nlen) {
        return false;
    }
    for (size_t i = 0; i + nlen <= hlen; i++) {
        if (memcmp(haystack + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static const char *detect_audio_mime(const uint8_t *b, size_t n) {
    if (!b || n < 3) {
        return NULL;
    }
    if (n >= 12 && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WAVE", 4) == 0) {
        return "audio/wav";
    }
    if (n >= 12 && memcmp(b, "FORM", 4) == 0 && memcmp(b + 8, "AIFF", 4) == 0) {
        return "audio/aiff";
    }
    if (memcmp(b, "ID3", 3) == 0) {
        return "audio/mpeg";
    }
    if (n >= 4 && memcmp(b, "OggS", 4) == 0) {
        static const uint8_t opus_tag[8] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd'};
        static const uint8_t vorbis_tag[7] = {0x01, 'v', 'o', 'r', 'b', 'i', 's'};
        if (mem_contains(b, n, opus_tag, sizeof(opus_tag)) ||
            mem_contains(b, n, vorbis_tag, sizeof(vorbis_tag))) {
            return "audio/ogg";
        }
    }
    if (n >= 4 && memcmp(b, "fLaC", 4) == 0) {
        return "audio/flac";
    }
    if (n >= 12 && memcmp(b + 4, "ftyp", 4) == 0) {
        return "audio/mp4";
    }
    if (n >= 4 && b[0] == 0xFF) {
        if ((b[1] & 0xF6u) == 0xF0u) {
            return "audio/aac";
        }
        if ((b[1] & 0xE0u) == 0xE0u && (b[1] & 0x06u) != 0 &&
            (b[2] & 0xF0u) != 0xF0u && (b[2] & 0xF0u) != 0 &&
            (b[2] & 0x0Cu) != 0x0Cu) {
            return "audio/mpeg";
        }
    }
    return NULL;
}

static const char *mime_from_extension(const char *filename) {
    const char *dot = strrchr(filename, '.');
    if (!dot || dot[1] == '\0') {
        return NULL;
    }
    char ext[24];
    size_t i = 0;
    for (; dot[i] != '\0' && i + 1 < sizeof(ext); i++) {
        ext[i] = (char)tolower((unsigned char)dot[i]);
    }
    ext[i] = '\0';

    static const struct {
        const char *ext;
        const char *mime;
    } table[] = {
        {".txt", "text/plain; charset=utf-8"},
        {".md", "text/markdown; charset=utf-8"},
        {".csv", "text/csv; charset=utf-8"},
        {".html", "text/html; charset=utf-8"},
        {".htm", "text/html; charset=utf-8"},
        {".css", "text/css; charset=utf-8"},
        {".js", "text/javascript; charset=utf-8"},
        {".mjs", "text/javascript; charset=utf-8"},
        {".json", "application/json"},
        {".xml", "application/xml"},
        {".svg", "image/svg+xml"},
        {".png", "image/png"},
        {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"},
        {".gif", "image/gif"},
        {".webp", "image/webp"},
        {".ico", "image/x-icon"},
        {".pdf", "application/pdf"},
        {".zip", "application/zip"},
        {".gz", "application/gzip"},
        {".tar", "application/x-tar"},
        {".mp3", "audio/mpeg"},
        {".wav", "audio/wav"},
        {".m4a", "audio/mp4"},
        {".aac", "audio/aac"},
        {".ogg", "audio/ogg"},
        {".opus", "audio/ogg"},
        {".flac", "audio/flac"},
        {".aif", "audio/aiff"},
        {".aiff", "audio/aiff"},
        {".mp4", "video/mp4"},
        {".webm", "video/webm"},
        {".woff2", "font/woff2"},
        {".wasm", "application/wasm"}
    };
    for (size_t k = 0; k < sizeof(table) / sizeof(table[0]); k++) {
        if (strcmp(ext, table[k].ext) == 0) {
            return table[k].mime;
        }
    }
    return NULL;
}

typedef enum RangeParseResult {
    RANGE_NONE = 0,
    RANGE_OK = 1,
    RANGE_UNSATISFIABLE = 2
} RangeParseResult;

/* Strict unsigned decimal parser: accepts ASCII digits only, never wraps
   negatives, and distinguishes non-digit syntax errors from uint64 overflow. */
static bool parse_strict_u64_digits(const char *s, size_t len, uint64_t *out, bool *out_overflow) {
    if (out_overflow) {
        *out_overflow = false;
    }
    if (!s || len == 0 || !out) {
        return false;
    }
    uint64_t val = 0;
    bool overflow = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < '0' || c > '9') {
            return false;
        }
        uint64_t d = (uint64_t)(c - '0');
        if (!overflow) {
            if (val > (UINT64_MAX - d) / 10u) {
                overflow = true;
            } else {
                val = val * 10u + d;
            }
        }
    }
    if (overflow) {
        if (out_overflow) {
            *out_overflow = true;
        }
        *out = UINT64_MAX;
        return true;
    }
    *out = val;
    return true;
}

static RangeParseResult parse_byte_range(const char *hdr, int64_t total_size, int64_t *out_start, int64_t *out_end) {
    if (!hdr || hdr[0] == '\0') {
        return RANGE_NONE;
    }
    while (*hdr == ' ' || *hdr == '\t') {
        hdr++;
    }
    if (strncasecmp(hdr, "bytes=", 6) != 0) {
        return RANGE_NONE;
    }
    const char *spec = hdr + 6;
    size_t slen = strlen(spec);
    while (slen > 0 && (spec[slen - 1] == ' ' || spec[slen - 1] == '\t')) {
        slen--;
    }
    if (slen == 0 || memchr(spec, ',', slen) != NULL) {
        /* Empty or multi-range: fall back to full entity */
        return RANGE_NONE;
    }

    const char *dash = (const char *)memchr(spec, '-', slen);
    if (!dash) {
        return RANGE_NONE;
    }

    size_t left_len = (size_t)(dash - spec);
    const char *right = dash + 1;
    size_t right_len = slen - left_len - 1;

    if (left_len == 0) {
        /* Suffix range: bytes=-N */
        uint64_t suffix = 0;
        bool suffix_ovf = false;
        if (!parse_strict_u64_digits(right, right_len, &suffix, &suffix_ovf)) {
            return RANGE_NONE;
        }
        if (total_size <= 0 || (!suffix_ovf && suffix == 0)) {
            return RANGE_UNSATISFIABLE;
        }
        int64_t take = (suffix_ovf || suffix >= (uint64_t)total_size) ? total_size : (int64_t)suffix;
        *out_start = total_size - take;
        *out_end = total_size - 1;
        return RANGE_OK;
    }

    uint64_t start = 0;
    bool start_ovf = false;
    if (!parse_strict_u64_digits(spec, left_len, &start, &start_ovf)) {
        return RANGE_NONE;
    }

    uint64_t end = 0;
    bool end_ovf = false;
    if (right_len > 0) {
        if (!parse_strict_u64_digits(right, right_len, &end, &end_ovf)) {
            return RANGE_NONE;
        }
        if (total_size <= 0 || start_ovf || start >= (uint64_t)total_size) {
            return RANGE_UNSATISFIABLE;
        }
        if (!end_ovf && end < start) {
            return RANGE_UNSATISFIABLE;
        }
        if (end_ovf || end >= (uint64_t)total_size) {
            end = (uint64_t)(total_size - 1);
        }
    } else {
        if (total_size <= 0 || start_ovf || start >= (uint64_t)total_size) {
            return RANGE_UNSATISFIABLE;
        }
        end = (uint64_t)(total_size - 1);
    }

    *out_start = (int64_t)start;
    *out_end = (int64_t)end;
    return RANGE_OK;
}

static bool format_http_date(time_t t, char out[64]) {
    static const char *const days[7] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
    };
    static const char *const months[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    struct tm tm_utc;
    if (!gmtime_r(&t, &tm_utc)) {
        out[0] = '\0';
        return false;
    }
    if (tm_utc.tm_wday < 0 || tm_utc.tm_wday > 6 ||
        tm_utc.tm_mon < 0 || tm_utc.tm_mon > 11) {
        out[0] = '\0';
        return false;
    }
    int n = snprintf(
        out, 64,
        "%s, %02d %s %04d %02d:%02d:%02d GMT",
        days[tm_utc.tm_wday],
        tm_utc.tm_mday,
        months[tm_utc.tm_mon],
        tm_utc.tm_year + 1900,
        tm_utc.tm_hour,
        tm_utc.tm_min,
        tm_utc.tm_sec
    );
    return n > 0 && n < 64;
}

/* Takes ownership of fd: either hands fd to resp->file_fd for 64 KiB streaming
   or closes fd immediately on HEAD / 0-byte / 416 responses. */
static void serve_fd_streaming(
    int fd,
    int64_t total_size,
    time_t mtime,
    bool is_head,
    const char *mime,
    const char *base_extra_headers,
    const char *range_header,
    const char *if_range_header,
    HttpResponse *resp
) {
    char last_mod[64];
    last_mod[0] = '\0';
    bool has_last_mod = format_http_date(mtime, last_mod);

    char etag[80];
    snprintf(etag, sizeof(etag), "\"%lld-%lld\"", (long long)mtime, (long long)total_size);

    char validator_hdrs[192];
    if (has_last_mod) {
        snprintf(validator_hdrs, sizeof(validator_hdrs),
                 "Last-Modified: %s\r\n"
                 "ETag: %s\r\n",
                 last_mod, etag);
    } else {
        snprintf(validator_hdrs, sizeof(validator_hdrs),
                 "ETag: %s\r\n",
                 etag);
    }

    const char *effective_range = range_header;
    if (if_range_header && if_range_header[0] != '\0') {
        const char *ir = if_range_header;
        while (*ir == ' ' || *ir == '\t') {
            ir++;
        }
        size_t irlen = strlen(ir);
        while (irlen > 0 && (ir[irlen - 1] == ' ' || ir[irlen - 1] == '\t')) {
            irlen--;
        }
        bool matches_etag = (irlen == strlen(etag) && memcmp(ir, etag, irlen) == 0);
        bool matches_lm = (has_last_mod && irlen == strlen(last_mod) && memcmp(ir, last_mod, irlen) == 0);
        if (!matches_etag && !matches_lm) {
            effective_range = NULL;
        }
    }

    int64_t start = 0;
    int64_t end = (total_size > 0) ? (total_size - 1) : 0;
    RangeParseResult rres = parse_byte_range(effective_range, total_size, &start, &end);

    if (rres == RANGE_UNSATISFIABLE) {
        close(fd);
        char hdr[512];
        snprintf(hdr, sizeof(hdr),
                 "%s"
                 "Accept-Ranges: bytes\r\n"
                 "Content-Range: bytes */%lld\r\n"
                 "X-Content-Type-Options: nosniff\r\n",
                 validator_hdrs, (long long)total_size);
        set_text_error(resp, 416, "Requested Range Not Satisfiable", hdr);
        return;
    }

    int64_t slice_len = (total_size == 0) ? 0 : (end - start + 1);
    resp->status = (rres == RANGE_OK) ? 206 : 200;
    snprintf(resp->content_type, sizeof(resp->content_type), "%s", mime);

    if (rres == RANGE_OK) {
        if (is_head) {
            snprintf(resp->extra_headers, sizeof(resp->extra_headers),
                     "%s"
                     "%s"
                     "Accept-Ranges: bytes\r\n"
                     "Content-Range: bytes %lld-%lld/%lld\r\n"
                     "Content-Length: %lld\r\n",
                     base_extra_headers, validator_hdrs,
                     (long long)start, (long long)end,
                     (long long)total_size, (long long)slice_len);
        } else {
            snprintf(resp->extra_headers, sizeof(resp->extra_headers),
                     "%s"
                     "%s"
                     "Accept-Ranges: bytes\r\n"
                     "Content-Range: bytes %lld-%lld/%lld\r\n",
                     base_extra_headers, validator_hdrs,
                     (long long)start, (long long)end,
                     (long long)total_size);
        }
    } else {
        if (is_head) {
            snprintf(resp->extra_headers, sizeof(resp->extra_headers),
                     "%s"
                     "%s"
                     "Accept-Ranges: bytes\r\n"
                     "Content-Length: %lld\r\n",
                     base_extra_headers, validator_hdrs, (long long)total_size);
        } else {
            snprintf(resp->extra_headers, sizeof(resp->extra_headers),
                     "%s"
                     "%s"
                     "Accept-Ranges: bytes\r\n",
                     base_extra_headers, validator_hdrs);
        }
    }

    resp->body = NULL;
    resp->body_len = 0;
    resp->owns_body = false;

    if (is_head || slice_len == 0) {
        close(fd);
        resp->file_fd = -1;
        resp->file_offset = 0;
        resp->file_len = 0;
        resp->is_streaming_file = false;
        return;
    }

    resp->file_fd = fd;
    resp->file_offset = start;
    resp->file_len = slice_len;
    resp->is_streaming_file = true;
}

static void format_content_disposition(const char *basename, char *out, size_t out_cap) {
    char escaped[320];
    size_t j = 0;
    bool has_non_ascii = false;
    for (size_t i = 0; basename[i] != '\0' && j + 2 < sizeof(escaped); i++) {
        unsigned char c = (unsigned char)basename[i];
        if (c < 32 || c == 127) {
            continue;
        }
        if (c >= 128) {
            has_non_ascii = true;
            escaped[j++] = '_';
            continue;
        }
        if (c == '"' || c == '\\') {
            escaped[j++] = '\\';
        }
        escaped[j++] = (char)c;
    }
    escaped[j] = '\0';
    if (escaped[0] == '\0') {
        snprintf(escaped, sizeof(escaped), "attachment");
    }

    if (has_non_ascii) {
        char encoded[1024];
        if (url_encode(basename, encoded, sizeof(encoded))) {
            int n = snprintf(out, out_cap, "attachment; filename=\"%s\"; filename*=UTF-8''%s", escaped, encoded);
            if (n > 0 && (size_t)n < out_cap) {
                return;
            }
        }
    }
    snprintf(out, out_cap, "attachment; filename=\"%s\"", escaped);
}

void handle_image_get(const HttpRequest *req, HttpResponse *resp) {
    if (!req || !resp) {
        return;
    }
    resp->file_fd = -1;
    resp->is_streaming_file = false;

    if (strcmp(req->method, "GET") != 0) {
        set_text_error(resp, 405, "Use GET", "Allow: GET\r\n");
        return;
    }

    char path[4096];
    if (!query_get(req->query, "path", path, sizeof(path)) || !files_is_abs_path(path)) {
        set_text_error(resp, 400, "Use An Absolute Image Path", NULL);
        return;
    }

    struct stat st;
    bool not_regular = false;
    int fd = open_regular_file_safe(path, &st, &not_regular);
    if (fd < 0) {
        if (not_regular) {
            set_text_error(resp, 413, "Image Is Too Large Or Unavailable", NULL);
        } else {
            set_text_error(resp, 404, "Image Is Unavailable", NULL);
        }
        return;
    }

    if ((uint64_t)st.st_size > MAX_UPLOAD_BYTES) {
        close(fd);
        set_text_error(resp, 413, "Image Is Too Large Or Unavailable", NULL);
        return;
    }

    uint8_t head[512];
    ssize_t n = pread(fd, head, sizeof(head), 0);
    if (n < 0) {
        n = 0;
    }
    const char *mime = detect_image_mime(head, (size_t)n);
    if (!mime) {
        close(fd);
        set_text_error(resp, 415, "Unsupported Image Format", NULL);
        return;
    }

    const char *base_hdrs =
        "X-Content-Type-Options: nosniff\r\n"
        "Cache-Control: private, max-age=300\r\n"
        "Content-Disposition: inline\r\n";
    serve_fd_streaming(fd, (int64_t)st.st_size, st.st_mtime, false, mime, base_hdrs,
                       req->range_header, req->if_range_header, resp);
}

void handle_audio_get(const HttpRequest *req, HttpResponse *resp) {
    if (!req || !resp) {
        return;
    }
    resp->file_fd = -1;
    resp->is_streaming_file = false;

    bool is_head = (strcmp(req->method, "HEAD") == 0);
    if (strcmp(req->method, "GET") != 0 && !is_head) {
        set_text_error(resp, 405, "Use GET Or HEAD", "Allow: GET, HEAD\r\n");
        return;
    }

    char path[4096];
    if (!query_get(req->query, "path", path, sizeof(path)) || !files_is_abs_path(path)) {
        set_text_error(resp, 400, "Use An Absolute Audio Path", NULL);
        return;
    }

    struct stat st;
    int fd = open_regular_file_safe(path, &st, NULL);
    if (fd < 0) {
        set_text_error(resp, 404, "Audio Is Unavailable", NULL);
        return;
    }

    if ((uint64_t)st.st_size > MAX_AUDIO_BYTES) {
        close(fd);
        set_text_error(resp, 413, "Audio Is Too Large Or Unavailable", NULL);
        return;
    }

    uint8_t head[512];
    ssize_t n = pread(fd, head, sizeof(head), 0);
    if (n < 0) {
        n = 0;
    }
    const char *mime = detect_audio_mime(head, (size_t)n);
    if (!mime) {
        close(fd);
        set_text_error(resp, 415, "Unsupported Audio Format", NULL);
        return;
    }

    const char *base_hdrs =
        "X-Content-Type-Options: nosniff\r\n"
        "Cache-Control: private, max-age=300\r\n"
        "Content-Disposition: inline\r\n";
    serve_fd_streaming(fd, (int64_t)st.st_size, st.st_mtime, is_head, mime, base_hdrs,
                       req->range_header, req->if_range_header, resp);
}

void handle_file_get(const HttpRequest *req, HttpResponse *resp) {
    if (!req || !resp) {
        return;
    }
    resp->file_fd = -1;
    resp->is_streaming_file = false;

    bool is_head = (strcmp(req->method, "HEAD") == 0);
    if (strcmp(req->method, "GET") != 0 && !is_head) {
        set_text_error(resp, 405, "Use GET Or HEAD", "Allow: GET, HEAD\r\n");
        return;
    }

    char path[4096];
    if (!query_get(req->query, "path", path, sizeof(path)) || !files_is_abs_path(path)) {
        set_text_error(resp, 400, "Use An Absolute File Path", NULL);
        return;
    }

    struct stat st;
    int fd = open_regular_file_safe(path, &st, NULL);
    if (fd < 0) {
        set_text_error(resp, 404, "File Is Unavailable", NULL);
        return;
    }

    const char *slash = strrchr(path, '/');
#ifdef _WIN32
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) {
        slash = bslash;
    }
#endif
    const char *basename = (slash && slash[1] != '\0') ? (slash + 1) : "attachment";

    const char *mime = mime_from_extension(basename);
    if (!mime) {
        uint8_t head[512];
        ssize_t n = pread(fd, head, sizeof(head), 0);
        if (n > 0) {
            mime = detect_audio_mime(head, (size_t)n);
        }
        if (!mime) {
            mime = "application/octet-stream";
        }
    }

    char disp[1536];
    format_content_disposition(basename, disp, sizeof(disp));

    char base_hdrs[1700];
    snprintf(base_hdrs, sizeof(base_hdrs),
             "X-Content-Type-Options: nosniff\r\n"
             "Cache-Control: private, no-store\r\n"
             "Content-Disposition: %s\r\n",
             disp);
    serve_fd_streaming(fd, (int64_t)st.st_size, st.st_mtime, is_head, mime, base_hdrs,
                       req->range_header, req->if_range_header, resp);
}

static const char *image_ext_for_ct(const char *ct) {
    if (strcmp(ct, "image/png") == 0) return ".png";
    if (strcmp(ct, "image/jpeg") == 0) return ".jpg";
    if (strcmp(ct, "image/gif") == 0) return ".gif";
    if (strcmp(ct, "image/webp") == 0) return ".webp";
    if (strcmp(ct, "image/heic") == 0) return ".heic";
    return NULL;
}

static void parse_base_content_type(const char *raw, char out[128]) {
    out[0] = '\0';
    if (!raw) {
        return;
    }
    while (*raw == ' ' || *raw == '\t') {
        raw++;
    }
    size_t j = 0;
    while (*raw != '\0' && *raw != ';' && j + 1 < 128) {
        out[j++] = (char)tolower((unsigned char)*raw);
        raw++;
    }
    while (j > 0 && (out[j - 1] == ' ' || out[j - 1] == '\t')) {
        j--;
    }
    out[j] = '\0';
}

static void sanitize_upload_name(const char *raw_header, char out[192]) {
    out[0] = '\0';
    if (!raw_header || raw_header[0] == '\0') {
        return;
    }
    char decoded[4096];
    if (!url_decode(raw_header, strlen(raw_header), decoded, sizeof(decoded))) {
        snprintf(decoded, sizeof(decoded), "%s", raw_header);
    }
    for (char *p = decoded; *p != '\0'; p++) {
        if (*p == '\\') {
            *p = '/';
        }
    }
    /* Strip trailing slashes before taking basename */
    size_t dlen = strlen(decoded);
    while (dlen > 0 && decoded[dlen - 1] == '/') {
        decoded[--dlen] = '\0';
    }
    const char *base = strrchr(decoded, '/');
    base = base ? (base + 1) : decoded;

    char cleaned[4096];
    size_t j = 0;
    for (size_t i = 0; base[i] != '\0' && j + 1 < sizeof(cleaned); i++) {
        unsigned char c = (unsigned char)base[i];
        if (c < 32 || strchr("<>:\"|?*", (int)c) != NULL) {
            cleaned[j++] = '_';
        } else {
            cleaned[j++] = (char)c;
        }
    }
    cleaned[j] = '\0';

    /* Trim leading and trailing spaces and dots */
    size_t start = 0;
    while (cleaned[start] == ' ' || cleaned[start] == '.') {
        start++;
    }
    size_t end = strlen(cleaned);
    while (end > start && (cleaned[end - 1] == ' ' || cleaned[end - 1] == '.')) {
        end--;
    }
    cleaned[end] = '\0';
    size_t clen = end - start;
    if (clen == 0) {
        return;
    }

    if (clen > 160) {
        const char *dot = strrchr(cleaned + start, '.');
        char ext[20];
        ext[0] = '\0';
        if (dot && dot > cleaned + start && (size_t)((cleaned + end) - dot) <= 16) {
            size_t elen = (size_t)((cleaned + end) - dot);
            memcpy(ext, dot, elen);
            ext[elen] = '\0';
        }
        snprintf(out, 192, "attachment%s", ext);
        return;
    }

    if (clen >= 192) {
        clen = 191;
    }
    memcpy(out, cleaned + start, clen);
    out[clen] = '\0';
}

void handle_upload_post(const HttpRequest *req, HttpResponse *resp) {
    if (!req || !resp) {
        return;
    }
    resp->file_fd = -1;
    resp->is_streaming_file = false;

    if (strcmp(req->method, "POST") != 0) {
        set_text_error(resp, 405, "POST a file", "Allow: POST\r\n");
        return;
    }
    if (req->body_len > MAX_UPLOAD_BYTES) {
        set_text_error(resp, 400, "File Must Be Smaller Than 25 MB", NULL);
        return;
    }

    char base_ct[128];
    parse_base_content_type(req->content_type, base_ct);
    bool is_image = (image_ext_for_ct(base_ct) != NULL);

    const char *actual_img_mime = NULL;
    if (is_image) {
        size_t head_len = req->body_len < 512 ? req->body_len : 512;
        actual_img_mime = detect_image_mime(req->body, head_len);
        if (!actual_img_mime) {
            set_text_error(resp, 400, "Unsupported Image. Choose a JPEG, PNG, WebP or GIF", NULL);
            return;
        }
    }

    char name[192];
    sanitize_upload_name(req->x_file_name, name);
    if (name[0] == '\0') {
        if (is_image && actual_img_mime) {
            const char *ext = image_ext_for_ct(actual_img_mime);
            snprintf(name, sizeof(name), "image%s", ext ? ext : ".bin");
        } else {
            snprintf(name, sizeof(name), "attachment");
        }
    }

#ifdef _WIN32
    const char *home = getenv("USERPROFILE");
    if (!home || home[0] == '\0') {
        home = getenv("HOME");
    }
    if (!home || home[0] == '\0') {
        home = getenv("TEMP");
    }
    if (!home || home[0] == '\0') {
        home = ".";
    }
#else
    const char *home = getenv("HOME");
    if (!home || home[0] == '\0') {
        struct passwd *pw = getpwuid(getuid());
        if (pw && pw->pw_dir && pw->pw_dir[0] != '\0') {
            home = pw->pw_dir;
        } else {
            home = "/tmp";
        }
    }
#endif
    char dir[768];
    int dn = snprintf(dir, sizeof(dir), "%s/.fastcontrol/uploads", home);
    if (dn <= 0 || (size_t)dn >= sizeof(dir) || !mkdir_p(dir, 0700)) {
        set_text_error(resp, 500, "Could Not Prepare Upload Folder", NULL);
        return;
    }

    char uuid_str[37];
    random_uuid(uuid_str);

    char full_path[1024];
    int pn = snprintf(full_path, sizeof(full_path), "%s/%s-%s", dir, uuid_str, name);
    if (pn <= 0 || (size_t)pn >= sizeof(full_path)) {
        set_text_error(resp, 400, "Upload Path Too Long", NULL);
        return;
    }

    static const uint8_t empty_sentinel = 0;
    const void *write_ptr = (req->body_len > 0 && req->body) ? (const void *)req->body : (const void *)&empty_sentinel;
    if (!write_file_atomic(full_path, write_ptr, req->body_len, 0600u)) {
        set_text_error(resp, 500, "Could Not Save File", NULL);
        return;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        set_text_error(resp, 500, "Out Of Memory", NULL);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "path", full_path);
    yyjson_mut_obj_add_str(doc, root, "kind", is_image ? "image" : "file");

    size_t json_len = 0;
    char *json_str = yyjson_mut_to_str(doc, &json_len);
    yyjson_mut_doc_free(doc);
    if (!json_str) {
        set_text_error(resp, 500, "Out Of Memory", NULL);
        return;
    }

    resp->status = 200;
    snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
    resp->extra_headers[0] = '\0';
    resp->body = (uint8_t *)json_str;
    resp->body_len = json_len;
    resp->owns_body = true;
}
