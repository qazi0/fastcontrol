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
#include "qrcodegen/qrcodegen.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

extern bool net_is_private_ipv4(const char *ip);

static bool validate_and_normalize_url(const char *raw, bool require_https, char out_url[256], char out_host[128]) {
    if (!raw || raw[0] == '\0') {
        return false;
    }
    const char *rest = NULL;
    bool is_https = false;
    if (strncmp(raw, "https://", 8) == 0) {
        rest = raw + 8;
        is_https = true;
    } else if (strncmp(raw, "http://", 7) == 0) {
        rest = raw + 7;
        is_https = false;
    } else {
        return false;
    }
    if (require_https && !is_https) {
        return false;
    }
    /* Reject query, fragment, userinfo, control chars, or spaces */
    for (const char *p = rest; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 32 || c == '?' || c == '#' || c == '@') {
            return false;
        }
    }
    const char *slash = strchr(rest, '/');
    size_t auth_len = slash ? (size_t)(slash - rest) : strlen(rest);
    if (auth_len == 0 || auth_len >= 200) {
        return false;
    }
    if (slash) {
        /* Only empty path or trailing "/" is valid */
        for (const char *p = slash; *p != '\0'; p++) {
            if (*p != '/') {
                return false;
            }
        }
    }

    char authority[200];
    memcpy(authority, rest, auth_len);
    authority[auth_len] = '\0';

    /* Extract hostname (handle [ipv6]:port or host:port) */
    char host[128];
    if (authority[0] == '[') {
        const char *rb = strchr(authority, ']');
        if (!rb || rb == authority + 1) {
            return false;
        }
        size_t hlen = (size_t)(rb - (authority + 1));
        if (hlen >= sizeof(host)) {
            return false;
        }
        memcpy(host, authority + 1, hlen);
        host[hlen] = '\0';
        if (rb[1] != '\0' && rb[1] != ':') {
            return false;
        }
    } else {
        const char *colon = strchr(authority, ':');
        size_t hlen = colon ? (size_t)(colon - authority) : strlen(authority);
        if (hlen == 0 || hlen >= sizeof(host)) {
            return false;
        }
        memcpy(host, authority, hlen);
        host[hlen] = '\0';
    }

    int written = snprintf(out_url, 256, "%s://%s", is_https ? "https" : "http", authority);
    if (written <= 0 || written >= 256) {
        return false;
    }
    snprintf(out_host, 128, "%s", host);
    return true;
}

RelayStatus pairing_build_link(const char *host_name, const char *const *urls, size_t url_count, const char *token, const char *pin, char *out_link, size_t out_cap) {
    if (!token || token[0] == '\0' || !out_link || out_cap < 32) {
        return STATUS_ERR_INVALID;
    }
    out_link[0] = '\0';

    bool require_https = (pin != NULL && pin[0] != '\0');
    char valid_urls[32][256];
    char valid_hosts[32][128];
    size_t valid_count = 0;

    if (urls) {
        for (size_t i = 0; i < url_count && valid_count < 32; i++) {
            if (validate_and_normalize_url(urls[i], require_https, valid_urls[valid_count], valid_hosts[valid_count])) {
                valid_count++;
            }
        }
    }
    if (valid_count == 0) {
        return STATUS_ERR_INVALID;
    }

    /* Prefer private IPv4 LAN for scan, retaining Tailscale in alts. */
    for (size_t i = 0; i < valid_count; i++) {
        if (net_is_private_ipv4(valid_hosts[i])) {
            if (i != 0) {
                char tmp_url[256];
                char tmp_host[128];
                memcpy(tmp_url, valid_urls[0], sizeof(tmp_url));
                memcpy(tmp_host, valid_hosts[0], sizeof(tmp_host));
                memcpy(valid_urls[0], valid_urls[i], sizeof(tmp_url));
                memcpy(valid_hosts[0], valid_hosts[i], sizeof(tmp_host));
                memcpy(valid_urls[i], tmp_url, sizeof(tmp_url));
                memcpy(valid_hosts[i], tmp_host, sizeof(tmp_host));
            }
            break;
        }
    }

    char enc_url[768];
    char enc_tok[384];
    char enc_name[768];
    if (!url_encode(valid_urls[0], enc_url, sizeof(enc_url)) ||
        !url_encode(token, enc_tok, sizeof(enc_tok)) ||
        !url_encode(host_name ? host_name : "", enc_name, sizeof(enc_name))) {
        return STATUS_ERR_INVALID;
    }

    StrBuf link;
    strbuf_init(&link);
    bool ok = strbuf_append_str(&link, "fastcontrol://pair?url=") &&
              strbuf_append_str(&link, enc_url) &&
              strbuf_append_str(&link, "&t=") &&
              strbuf_append_str(&link, enc_tok) &&
              strbuf_append_str(&link, "&name=") &&
              strbuf_append_str(&link, enc_name);

    if (ok && require_https) {
        char enc_pin[256];
        ok = url_encode(pin, enc_pin, sizeof(enc_pin)) &&
             strbuf_append_str(&link, "&pin=") &&
             strbuf_append_str(&link, enc_pin);
    }

    if (ok && valid_count > 1) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (!doc) {
            ok = false;
        } else {
            yyjson_mut_val *arr = yyjson_mut_arr(doc);
            yyjson_mut_doc_set_root(doc, arr);
            for (size_t i = 1; i < valid_count; i++) {
                yyjson_mut_arr_add_str(doc, arr, valid_urls[i]);
            }
            size_t alts_len = 0;
            char *alts_json = yyjson_mut_to_str(doc, &alts_len);
            yyjson_mut_doc_free(doc);
            if (!alts_json) {
                ok = false;
            } else {
                size_t enc_cap = alts_len * 3 + 16;
                char *enc_alts = (char *)malloc(enc_cap);
                if (!enc_alts || !url_encode(alts_json, enc_alts, enc_cap)) {
                    ok = false;
                } else {
                    ok = strbuf_append_str(&link, "&alts=") && strbuf_append_str(&link, enc_alts);
                }
                free(enc_alts);
                free(alts_json);
            }
        }
    }

    if (ok) {
#if defined(__APPLE__)
        ok = strbuf_append_str(&link, "&platform=darwin");
#elif defined(_WIN32)
        ok = strbuf_append_str(&link, "&platform=windows");
#else
        ok = strbuf_append_str(&link, "&platform=linux");
#endif
    }

    if (!ok || link.len > 2048 || link.len + 1 > out_cap) {
        strbuf_free(&link);
        return STATUS_ERR_INVALID;
    }

    memcpy(out_link, link.data, link.len + 1);
    strbuf_free(&link);
    return STATUS_OK;
}

void qr_print_terminal(const char *text) {
    if (!text || text[0] == '\0') {
        return;
    }
    uint8_t *temp_buf = (uint8_t *)malloc(qrcodegen_BUFFER_LEN_MAX);
    uint8_t *qr_buf = (uint8_t *)malloc(qrcodegen_BUFFER_LEN_MAX);
    if (!temp_buf || !qr_buf) {
        free(temp_buf);
        free(qr_buf);
        return;
    }

    bool ok = qrcodegen_encodeText(
        text, temp_buf, qr_buf,
        qrcodegen_Ecc_LOW,
        qrcodegen_VERSION_MIN,
        qrcodegen_VERSION_MAX,
        qrcodegen_Mask_AUTO,
        true
    );
    free(temp_buf);
    if (!ok) {
        free(qr_buf);
        return;
    }

    int size = qrcodegen_getSize(qr_buf);
    const int quiet = 4;
    bool use_tty_colors = (isatty(STDOUT_FILENO) != 0);

    if (use_tty_colors) {
        fputs("\x1b[97;40m", stdout);
    }

    /* Render two QR rows per terminal line using UTF-8 half-block glyphs.
       With bright-white foreground on black background, light modules are
       foreground blocks and dark modules are background spaces. */
    for (int y = -quiet; y < size + quiet; y += 2) {
        for (int x = -quiet; x < size + quiet; x++) {
            bool top_dark = (x >= 0 && x < size && y >= 0 && y < size)
                ? qrcodegen_getModule(qr_buf, x, y) : false;
            bool bot_dark = (x >= 0 && x < size && (y + 1) >= 0 && (y + 1) < size)
                ? qrcodegen_getModule(qr_buf, x, y + 1) : false;
            if (!top_dark && !bot_dark) {
                fputs("\xE2\x96\x88", stdout); /* FULL BLOCK */
            } else if (!top_dark && bot_dark) {
                fputs("\xE2\x96\x80", stdout); /* UPPER HALF BLOCK */
            } else if (top_dark && !bot_dark) {
                fputs("\xE2\x96\x84", stdout); /* LOWER HALF BLOCK */
            } else {
                fputc(' ', stdout);
            }
        }
        fputc('\n', stdout);
    }

    if (use_tty_colors) {
        fputs("\x1b[0m", stdout);
    }
    fflush(stdout);
    free(qr_buf);
}

static bool http_loopback_request(const char *method, const char *path, int port, const char *token, int *out_status, StrBuf *out_body) {
    *out_status = 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }

    struct timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    char req[512];
    int req_len = snprintf(
        req, sizeof(req),
        "%s %s HTTP/1.1\r\n"
        "Host: 127.0.0.1:%d\r\n"
        "Authorization: Bearer %s\r\n"
        "Content-Length: 0\r\n"
        "Connection: close\r\n\r\n",
        method, path, port, token
    );
    if (req_len <= 0 || (size_t)req_len >= sizeof(req)) {
        close(fd);
        return false;
    }

    size_t sent = 0;
    while (sent < (size_t)req_len) {
        ssize_t n = send(fd, req + sent, (size_t)req_len - sent, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            close(fd);
            return false;
        }
        sent += (size_t)n;
    }

    StrBuf raw;
    strbuf_init(&raw);
    char chunk[4096];
    const size_t max_resp = 32u * 1024u;
    for (;;) {
        ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            strbuf_free(&raw);
            close(fd);
            return false;
        }
        if (n == 0) {
            break;
        }
        if (raw.len + (size_t)n > max_resp) {
            size_t take = max_resp - raw.len;
            if (take > 0) {
                (void)strbuf_append(&raw, chunk, take);
            }
            break;
        }
        if (!strbuf_append(&raw, chunk, (size_t)n)) {
            strbuf_free(&raw);
            close(fd);
            return false;
        }
    }
    close(fd);

    if (!raw.data || raw.len < 12) {
        strbuf_free(&raw);
        return false;
    }
    const char *hdr_end = strstr(raw.data, "\r\n\r\n");
    if (!hdr_end) {
        strbuf_free(&raw);
        return false;
    }

    int status = 0;
    if (sscanf(raw.data, "HTTP/%*d.%*d %d", &status) != 1) {
        strbuf_free(&raw);
        return false;
    }
    *out_status = status;

    const char *body_start = hdr_end + 4;
    size_t body_len = raw.len - (size_t)(body_start - raw.data);
    if (body_len > 16u * 1024u) {
        body_len = 16u * 1024u;
    }

    /* Check if Transfer-Encoding: chunked is present in response headers */
    bool is_chunked = false;
    const char *line = raw.data;
    while (line < hdr_end) {
        const char *eol = strstr(line, "\r\n");
        if (!eol || eol > hdr_end) {
            break;
        }
        if ((size_t)(eol - line) >= 18 && strncasecmp(line, "Transfer-Encoding:", 18) == 0) {
            const char *v = line + 18;
            while (v < eol) {
                if (strncasecmp(v, "chunked", 7) == 0) {
                    is_chunked = true;
                    break;
                }
                v++;
            }
        }
        line = eol + 2;
    }

    if (!is_chunked) {
        (void)strbuf_append(out_body, body_start, body_len);
    } else {
        const char *p = body_start;
        const char *end = body_start + body_len;
        while (p < end) {
            const char *crlf = strstr(p, "\r\n");
            if (!crlf || crlf >= end) {
                break;
            }
            unsigned long clen = strtoul(p, NULL, 16);
            p = crlf + 2;
            if (clen == 0) {
                break;
            }
            if ((size_t)(end - p) < clen) {
                break;
            }
            (void)strbuf_append(out_body, p, (size_t)clen);
            p += clen;
            if (p + 2 <= end && p[0] == '\r' && p[1] == '\n') {
                p += 2;
            }
        }
    }

    strbuf_free(&raw);
    return true;
}

RelayStatus pairing_cli_fetch_and_print(int port, const char *token) {
    if (port <= 0 || port > 65535 || !token || token[0] == '\0') {
        return STATUS_ERR_INVALID;
    }

    uint64_t deadline = monotonic_ms() + 8000u;
    for (;;) {
        int status = 0;
        StrBuf body;
        strbuf_init(&body);
        if (http_loopback_request("GET", "/pairing", port, token, &status, &body)) {
            if (status == 401) {
                strbuf_free(&body);
                fprintf(stderr, "Pairing credentials do not match the running relay\n");
                return STATUS_ERR_AUTH;
            }
            if (status == 404) {
                strbuf_free(&body);
                fprintf(stderr, "Update the running relay before showing its pairing QR\n");
                return STATUS_ERR_NOT_FOUND;
            }
            if (status == 200 && body.data && body.len > 0) {
                yyjson_doc *doc = yyjson_read(body.data, body.len, 0);
                if (doc) {
                    yyjson_val *root = yyjson_doc_get_root(doc);
                    const char *host = yyjson_get_str(yyjson_obj_get(root, "host"));
                    const char *pin = yyjson_get_str(yyjson_obj_get(root, "pin"));
                    yyjson_val *urls_val = yyjson_obj_get(root, "urls");

                    const char *url_ptrs[32];
                    size_t url_count = 0;
                    if (urls_val && yyjson_is_arr(urls_val)) {
                        size_t idx = 0;
                        size_t max_i = 0;
                        yyjson_val *item = NULL;
                        yyjson_arr_foreach(urls_val, idx, max_i, item) {
                            const char *u = yyjson_get_str(item);
                            if (u && url_count < 32) {
                                url_ptrs[url_count++] = u;
                            }
                        }
                    }

                    char pair_uri[2064];
                    RelayStatus st = pairing_build_link(
                        host ? host : "", url_ptrs, url_count, token, pin, pair_uri, sizeof(pair_uri)
                    );
                    if (st == STATUS_OK) {
                        char code_fmt[16] = "";
                        int cstatus = 0;
                        StrBuf cbody;
                        strbuf_init(&cbody);
                        if (http_loopback_request("POST", "/api/pair/code", port, token, &cstatus, &cbody) &&
                            cstatus == 200 && cbody.data && cbody.len > 0) {
                            yyjson_doc *cdoc = yyjson_read(cbody.data, cbody.len, 0);
                            if (cdoc) {
                                yyjson_val *croot = yyjson_doc_get_root(cdoc);
                                const char *fmt = yyjson_get_str(yyjson_obj_get(croot, "formatted"));
                                if (fmt && fmt[0]) snprintf(code_fmt, sizeof(code_fmt), "%s", fmt);
                                yyjson_doc_free(cdoc);
                            }
                        }
                        strbuf_free(&cbody);
                        printf("\nPair with %s\n", host ? host : "this computer");
                        if (code_fmt[0]) {
                            printf("6-Digit Pairing Code: %s (Valid For 5 Minutes)\n", code_fmt);
                        }
                        printf("Or scan this QR with your phone camera and open fastcontrol.\n\n");
                        qr_print_terminal(pair_uri);
                        yyjson_doc_free(doc);
                        strbuf_free(&body);
                        return STATUS_OK;
                    }
                    yyjson_doc_free(doc);
                }
            }
        }
        strbuf_free(&body);

        if (monotonic_ms() >= deadline) {
            fprintf(stderr, "The relay is not ready. Start fastcontrol and connect Wi-Fi or Tailscale, then run -pair again\n");
            return STATUS_ERR_TIMEOUT;
        }
        struct timespec ts = {0, 250000000L}; /* 250 ms */
        nanosleep(&ts, NULL);
    }
}
