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
#include "screen/fc_gui.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
#endif
#endif

#ifndef O_BINARY
#define O_BINARY 0
#endif

extern bool net_is_loopback_ip(const char *ip);
extern void ws_serve_connection_ex(
    Hub *hub,
    int fd,
    void *ssl_handle,
    const char *sec_ws_key,
    const char *sec_ws_extensions,
    bool events_only,
    const uint8_t *prefetched,
    size_t prefetched_len,
    const atomic_int *server_stop_flag
);

#define MAX_LISTENERS 32u
#define MAX_HDR_BYTES (64u * 1024u)
#define MAX_CHUNKED_WIRE_BYTES (32u * 1024u * 1024u)
#define MAX_ACTIVE_HTTP_CONNS 128u
#define MAX_ACTIVE_CONNS_PER_PEER 48u
#define HEADER_READ_DEADLINE_MS 10000u
#define RECONCILE_INTERVAL_MS 5000u
#define STREAM_CHUNK_BYTES (64u * 1024u)

#ifdef MAX_TRANSCRIBE_BYTES
#undef MAX_TRANSCRIBE_BYTES
#endif
#define MAX_TRANSCRIBE_BYTES (128u * 1024u * 1024u)

typedef struct Listener {
    int fd;
    char ip[64];
    bool use_tls;
} Listener;

typedef struct FailLog {
    char ip[64];
    int last_errno;
} FailLog;

typedef struct ConnSlot {
    bool in_use;
    int fd;
    char peer_ip[64];
} ConnSlot;

struct HttpServer {
    Hub *hub;
    TlsContext *tls_ctx;
    int port;
    bool auto_bind;
    char fixed_ips[MAX_LISTENERS][64];
    size_t fixed_ip_count;

    Listener listeners[MAX_LISTENERS];
    size_t listener_count;
    FailLog fail_logs[MAX_LISTENERS];
    size_t fail_log_count;
    char last_wanted_ips[MAX_LISTENERS][64];
    size_t last_wanted_count;
    char cached_ts_host[256];
    uint64_t next_ts_check_ms;

    int stop_pipe[2];
    atomic_int stop_flag;
    pthread_t accept_thread;
    bool accept_started;

    pthread_mutex_t conn_mu;
    pthread_cond_t conn_cv;
    size_t active_conns;
    ConnSlot slots[MAX_ACTIVE_HTTP_CONNS];
};

static void normalize_peer_ip(const struct sockaddr_storage *peer, char out_ip[64]) {
    if (!out_ip) {
        return;
    }
    out_ip[0] = '\0';
    if (!peer) {
        return;
    }
    if (peer->ss_family == AF_INET) {
        const struct sockaddr_in *sin4 = (const struct sockaddr_in *)peer;
        if (!inet_ntop(AF_INET, &sin4->sin_addr, out_ip, 64)) {
            out_ip[0] = '\0';
        }
        return;
    }
    if (peer->ss_family == AF_INET6) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)peer;
        const uint8_t *b = (const uint8_t *)sin6->sin6_addr.s6_addr;
        bool is_v4mapped = (b[10] == 0xFFu && b[11] == 0xFFu);
        if (is_v4mapped) {
            for (size_t i = 0u; i < 10u; i++) {
                if (b[i] != 0u) {
                    is_v4mapped = false;
                    break;
                }
            }
        }
        if (is_v4mapped) {
            struct in_addr v4;
            memcpy(&v4, b + 12, sizeof(v4));
            if (!inet_ntop(AF_INET, &v4, out_ip, 64)) {
                out_ip[0] = '\0';
            }
            return;
        }
        if (!inet_ntop(AF_INET6, &sin6->sin6_addr, out_ip, 64)) {
            out_ip[0] = '\0';
        }
    }
}

static size_t claim_conn_slot_locked(
    HttpServer *srv,
    int cfd,
    const char *peer_ip,
    bool *out_peer_capped
) {
    if (out_peer_capped) {
        *out_peer_capped = false;
    }
    size_t peer_conns = 0u;
    size_t free_slot = MAX_ACTIVE_HTTP_CONNS;
    bool has_peer = (peer_ip != NULL && peer_ip[0] != '\0');
    for (size_t s = 0u; s < MAX_ACTIVE_HTTP_CONNS; s++) {
        if (srv->slots[s].in_use) {
            if (has_peer && strcmp(srv->slots[s].peer_ip, peer_ip) == 0) {
                peer_conns++;
            }
        } else if (free_slot == MAX_ACTIVE_HTTP_CONNS) {
            free_slot = s;
        }
    }
    if (has_peer && peer_conns >= MAX_ACTIVE_CONNS_PER_PEER) {
        if (out_peer_capped) {
            *out_peer_capped = true;
        }
        return MAX_ACTIVE_HTTP_CONNS;
    }
    if (free_slot >= MAX_ACTIVE_HTTP_CONNS) {
        return MAX_ACTIVE_HTTP_CONNS;
    }
    srv->slots[free_slot].in_use = true;
    srv->slots[free_slot].fd = cfd;
    if (has_peer) {
        (void)snprintf(srv->slots[free_slot].peer_ip, sizeof(srv->slots[free_slot].peer_ip), "%s", peer_ip);
    } else {
        srv->slots[free_slot].peer_ip[0] = '\0';
    }
    srv->active_conns++;
    return free_slot;
}

static void release_conn_slot_locked(HttpServer *srv, size_t slot_idx) {
    if (!srv || slot_idx >= MAX_ACTIVE_HTTP_CONNS) {
        return;
    }
    srv->slots[slot_idx].peer_ip[0] = '\0';
    srv->slots[slot_idx].fd = -1;
    srv->slots[slot_idx].in_use = false;
    if (srv->active_conns > 0u) {
        srv->active_conns--;
    }
    if (srv->active_conns == 0u) {
        pthread_cond_broadcast(&srv->conn_cv);
    }
}

typedef struct ConnJob {
    HttpServer *srv;
    int fd;
    bool use_tls;
    size_t slot_idx;
} ConnJob;

static const char *http_status_text(int status) {
    switch (status) {
        case 100: return "Continue";
        case 101: return "Switching Protocols";
        case 200: return "OK";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 414: return "URI Too Long";
        case 415: return "Unsupported Media Type";
        case 416: return "Range Not Satisfiable";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return "OK";
    }
}

static bool poll_wait_fd(int fd, short events, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = events;
    pfd.revents = 0;
    for (;;) {
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr < 0 && errno == EINTR) {
            continue;
        }
        return pr > 0;
    }
}

static bool conn_write_all(int fd, SSL *ssl, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        if (ssl) {
            int chunk = (len - sent > 65536u) ? 65536 : (int)(len - sent);
            int n = SSL_write(ssl, p + sent, chunk);
            if (n <= 0) {
                int err = SSL_get_error(ssl, n);
                if (err == SSL_ERROR_WANT_READ) {
                    if (!poll_wait_fd(fd, POLLIN, 10000)) {
                        return false;
                    }
                    continue;
                }
                if (err == SSL_ERROR_WANT_WRITE) {
                    if (!poll_wait_fd(fd, POLLOUT, 10000)) {
                        return false;
                    }
                    continue;
                }
                return false;
            }
            sent += (size_t)n;
        } else {
            ssize_t n = send(fd, p + sent, len - sent, 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                return false;
            }
            sent += (size_t)n;
        }
    }
    return true;
}

static ssize_t conn_read_some_timeout(int fd, SSL *ssl, void *buf, size_t cap, int timeout_ms) {
    if (timeout_ms <= 0) {
        return -1;
    }
    if (!ssl || SSL_pending(ssl) <= 0) {
        if (!poll_wait_fd(fd, POLLIN, timeout_ms)) {
            return -1;
        }
    }
    for (;;) {
        if (ssl) {
            int n = SSL_read(ssl, buf, (int)cap);
            if (n > 0) {
                return (ssize_t)n;
            }
            int err = SSL_get_error(ssl, n);
            if (err == SSL_ERROR_WANT_READ) {
                if (!poll_wait_fd(fd, POLLIN, timeout_ms)) {
                    return -1;
                }
                continue;
            }
            if (err == SSL_ERROR_WANT_WRITE) {
                if (!poll_wait_fd(fd, POLLOUT, timeout_ms)) {
                    return -1;
                }
                continue;
            }
            return (n == 0) ? 0 : -1;
        }
        ssize_t n = recv(fd, buf, cap, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return n;
    }
}

/* Briefly absorb buffered request bytes before closing after 413 so WebViews
   reliably receive the HTTP 413 response rather than seeing TCP RST. */
static void brief_drain_before_close(int fd, SSL *ssl) {
    if (!ssl) {
        (void)shutdown(fd, SHUT_WR);
    }
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0 && (fl & O_NONBLOCK) == 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    uint64_t deadline = monotonic_ms() + 150u;
    size_t drained = 0;
    uint8_t discard[4096];
    while (drained < 65536u) {
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            break;
        }
        int rem_ms = (int)(deadline - now);
        if (!poll_wait_fd(fd, POLLIN, rem_ms)) {
            break;
        }
        if (ssl) {
            int n = SSL_read(ssl, discard, (int)sizeof(discard));
            if (n <= 0) {
                int err = SSL_get_error(ssl, n);
                if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                    continue;
                }
                break;
            }
            drained += (size_t)n;
        } else {
            ssize_t n = recv(fd, discard, sizeof(discard), 0);
            if (n <= 0) {
                if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                    continue;
                }
                break;
            }
            drained += (size_t)n;
        }
    }
}

static bool str_contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p != '\0'; p++) {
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

static bool parse_strict_content_length(const char *s, size_t *out_val) {
    if (!s || s[0] == '\0' || !out_val) {
        return false;
    }
    size_t val = 0;
    for (const char *p = s; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        size_t digit = (size_t)(*p - '0');
        if (val > (SIZE_MAX - digit) / 10u) {
            return false;
        }
        val = val * 10u + digit;
    }
    *out_val = val;
    return true;
}

static void sanitize_header_value(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (!src) {
        return;
    }
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\r' || c == '\n' || c == '\0') {
            continue;
        }
        dst[j++] = (char)c;
    }
    dst[j] = '\0';
}

static bool check_auth(Hub *hub, const HttpRequest *req) {
    const RelayConfig *cfg = hub_config(hub);
    if (!cfg || cfg->token[0] == '\0') {
        return false;
    }
    char provided[512];
    provided[0] = '\0';

    if (strncmp(req->auth_header, "Bearer ", 7) == 0) {
        snprintf(provided, sizeof(provided), "%s", req->auth_header + 7);
    } else {
        (void)query_get(req->query, "t", provided, sizeof(provided));
    }

    return constant_time_eq(provided, strlen(provided), cfg->token, strlen(cfg->token));
}

static bool send_http_response(
    HttpServer *srv,
    int fd,
    SSL *ssl,
    const HttpRequest *req,
    const HttpResponse *resp,
    const char *cors_headers,
    bool keep_alive
) {
    int status = resp->status > 0 ? resp->status : 200;
    bool is_head = (req && strcmp(req->method, "HEAD") == 0);
    bool no_body_status = (status == 204 || status == 304 || (status >= 100 && status < 200));
    bool has_cl_in_extra = str_contains_ci(resp->extra_headers, "Content-Length:");
    bool streaming = (resp->is_streaming_file && resp->file_fd >= 0);

    StrBuf hdr;
    strbuf_init(&hdr);
    char line[512];
    int n = snprintf(line, sizeof(line), "HTTP/1.1 %d %s\r\n", status, http_status_text(status));
    if (n > 0) {
        (void)strbuf_append(&hdr, line, (size_t)n);
    }
    if (cors_headers && cors_headers[0] != '\0') {
        (void)strbuf_append_str(&hdr, cors_headers);
    }
    if (resp->content_type[0] != '\0' && !no_body_status) {
        n = snprintf(line, sizeof(line), "Content-Type: %s\r\n", resp->content_type);
        if (n > 0) {
            (void)strbuf_append(&hdr, line, (size_t)n);
        }
    }
    if (resp->extra_headers[0] != '\0') {
        (void)strbuf_append_str(&hdr, resp->extra_headers);
    }
    if (!no_body_status && !has_cl_in_extra) {
        if (streaming) {
            n = snprintf(line, sizeof(line), "Content-Length: %lld\r\n", (long long)resp->file_len);
        } else {
            n = snprintf(line, sizeof(line), "Content-Length: %zu\r\n", resp->body_len);
        }
        if (n > 0) {
            (void)strbuf_append(&hdr, line, (size_t)n);
        }
    }
    (void)strbuf_append_str(&hdr, keep_alive ? "Connection: keep-alive\r\n\r\n" : "Connection: close\r\n\r\n");

    bool ok = true;
    if (hdr.data && hdr.len > 0) {
        ok = conn_write_all(fd, ssl, hdr.data, hdr.len);
    }
    strbuf_free(&hdr);
    if (!ok || is_head || no_body_status) {
        return ok;
    }

    if (streaming && resp->file_len > 0) {
        uint8_t *chunk = (uint8_t *)malloc(STREAM_CHUNK_BYTES);
        if (!chunk) {
            return false;
        }
        int64_t off = resp->file_offset;
        int64_t rem = resp->file_len;
        while (rem > 0) {
            if (atomic_load_explicit(&srv->stop_flag, memory_order_acquire) != 0 ||
                hub_stopping(srv->hub)) {
                ok = false;
                break;
            }
            size_t want = (rem > (int64_t)STREAM_CHUNK_BYTES) ? STREAM_CHUNK_BYTES : (size_t)rem;
            ssize_t r = pread(resp->file_fd, chunk, want, (off_t)off);
            if (r < 0) {
                if (errno == EINTR) {
                    continue;
                }
                ok = false;
                break;
            }
            if (r == 0) {
                ok = false;
                break;
            }
            if (!conn_write_all(fd, ssl, chunk, (size_t)r)) {
                ok = false;
                break;
            }
            off += (int64_t)r;
            rem -= (int64_t)r;
        }
        free(chunk);
        return ok;
    }

    if (resp->body && resp->body_len > 0) {
        ok = conn_write_all(fd, ssl, resp->body, resp->body_len);
    }
    return ok;
}

static void resp_init(HttpResponse *resp) {
    memset(resp, 0, sizeof(*resp));
    resp->file_fd = -1;
}

static void resp_cleanup(HttpResponse *resp) {
    if (!resp) {
        return;
    }
    if (resp->file_fd >= 0) {
        close(resp->file_fd);
        resp->file_fd = -1;
    }
    resp->is_streaming_file = false;
    if (resp->owns_body && resp->body) {
        free(resp->body);
        resp->body = NULL;
    }
    resp->owns_body = false;
    resp->body_len = 0;
}

static void resp_set_plain(HttpResponse *resp, int status, const char *msg) {
    resp->status = status;
    resp->file_fd = -1;
    resp->is_streaming_file = false;
    snprintf(resp->content_type, sizeof(resp->content_type), "text/plain; charset=utf-8");
    resp->extra_headers[0] = '\0';
    size_t len = msg ? strlen(msg) : 0;
    uint8_t *b = (uint8_t *)malloc(len + 2);
    if (b) {
        if (len > 0) memcpy(b, msg, len);
        b[len] = '\n';
        b[len + 1] = '\0';
        resp->body = b;
        resp->body_len = len + 1;
        resp->owns_body = true;
    } else {
        resp->body = NULL;
        resp->body_len = 0;
        resp->owns_body = false;
    }
}

static const char *fc_host_platform_str(void) {
#if defined(__APPLE__)
    return "darwin";
#elif defined(_WIN32)
    return "windows";
#else
    return "linux";
#endif
}

static void handle_pairing_get(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (strcmp(req->method, "GET") != 0) {
        resp_set_plain(resp, 405, "GET required");
        snprintf(resp->extra_headers, sizeof(resp->extra_headers), "Allow: GET\r\n");
        return;
    }

    char urls[32][256];
    char pin[128];
    pin[0] = '\0';
    size_t url_count = hub_get_addresses(hub, urls, 32, pin, sizeof(pin));
    const RelayConfig *cfg = hub_config(hub);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        resp_set_plain(resp, 500, "Out Of Memory");
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "host", (cfg && cfg->host_name[0] != '\0') ? cfg->host_name : "fastcontrol");
    yyjson_mut_obj_add_str(doc, root, "platform", fc_host_platform_str());

    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < url_count; i++) {
        yyjson_mut_arr_add_str(doc, arr, urls[i]);
    }
    yyjson_mut_obj_add_val(doc, root, "urls", arr);

    if (pin[0] != '\0') {
        yyjson_mut_obj_add_str(doc, root, "pin", pin);
    }

    ScreenHost *sh = hub_screen_host(hub);
    SpeechManager *sp = hub_speech(hub);
    bool has_screen = screen_host_available(sh);
    uint16_t udp_port = has_screen ? screen_host_udp_port(sh) : 0u;
    if (udp_port > 0u) {
        yyjson_mut_obj_add_uint(doc, root, "udpPort", udp_port);
    }
    yyjson_mut_val *caps = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, caps, "agents", true);
    yyjson_mut_obj_add_bool(doc, caps, "screen", has_screen);
    yyjson_mut_obj_add_bool(doc, caps, "gui", fc_gui_platform_available());
    yyjson_mut_obj_add_bool(doc, caps, "voice", speech_available(sp) || host_freefall_available());
#if defined(__APPLE__) || defined(_WIN32)
    yyjson_mut_obj_add_bool(doc, caps, "clipboard", true);
#else
    yyjson_mut_obj_add_bool(doc, caps, "clipboard", false);
#endif
    yyjson_mut_obj_add_bool(doc, caps, "freefall", host_freefall_available());
    yyjson_mut_obj_add_val(doc, root, "capabilities", caps);

    size_t json_len = 0;
    char *json_str = yyjson_mut_to_str(doc, &json_len);
    yyjson_mut_doc_free(doc);
    if (!json_str) {
        resp_set_plain(resp, 500, "Out Of Memory");
        return;
    }

    resp->status = 200;
    snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
    snprintf(resp->extra_headers, sizeof(resp->extra_headers), "Cache-Control: no-store\r\n");
    resp->body = (uint8_t *)json_str;
    resp->body_len = json_len;
    resp->owns_body = true;
}

static void resp_set_json_error(HttpResponse *resp, int status, const char *msg, const char *allow);

static void handle_pair_code_post(Hub *hub, HttpResponse *resp) {
    char code[7];
    uint32_t ttl_sec = 0u;
    if (!hub_generate_pair_code(hub, code, &ttl_sec)) {
        resp_set_json_error(resp, 500, "Could Not Generate Pairing Code", NULL);
        return;
    }
    const RelayConfig *cfg = hub_config(hub);
    char formatted[16];
    snprintf(formatted, sizeof(formatted), "%.3s %.3s", code, code + 3);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        resp_set_json_error(resp, 500, "Out Of Memory", NULL);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_strcpy(doc, root, "code", code);
    yyjson_mut_obj_add_strcpy(doc, root, "formatted", formatted);
    yyjson_mut_obj_add_uint(doc, root, "expiresInSec", ttl_sec);
    yyjson_mut_obj_add_strcpy(doc, root, "host", (cfg && cfg->host_name[0]) ? cfg->host_name : "fastcontrol");
    yyjson_mut_obj_add_str(doc, root, "platform", fc_host_platform_str());
    size_t len = 0u;
    char *json = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    if (!json) {
        resp_set_json_error(resp, 500, "Out Of Memory", NULL);
        return;
    }
    resp->status = 200;
    snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
    snprintf(resp->extra_headers, sizeof(resp->extra_headers), "Cache-Control: no-store\r\n");
    resp->body = (uint8_t *)json;
    resp->body_len = len;
    resp->owns_body = true;
}

static void handle_pair_exchange_post(Hub *hub, const HttpRequest *req, HttpResponse *resp) {
    if (!req->body || req->body_len == 0u || req->body_len > 1024u) {
        resp_set_json_error(resp, 400, "Enter The 6-Digit Pairing Code", NULL);
        return;
    }
    yyjson_doc *idoc = yyjson_read((const char *)req->body, req->body_len, 0);
    if (!idoc) {
        resp_set_json_error(resp, 400, "Invalid JSON", NULL);
        return;
    }
    yyjson_val *iroot = yyjson_doc_get_root(idoc);
    yyjson_val *vcode = (iroot && yyjson_is_obj(iroot)) ? yyjson_obj_get(iroot, "code") : NULL;
    char code_buf[32] = "";
    if (vcode && yyjson_is_str(vcode)) {
        snprintf(code_buf, sizeof(code_buf), "%s", yyjson_get_str(vcode));
    }
    yyjson_doc_free(idoc);

    if (!hub_exchange_pair_code(hub, code_buf)) {
        resp_set_json_error(resp, 401, "Invalid Or Expired Pairing Code", NULL);
        return;
    }

    const RelayConfig *cfg = hub_config(hub);
    char urls[32][256];
    char pin[128];
    pin[0] = '\0';
    size_t url_count = hub_get_addresses(hub, urls, 32, pin, sizeof(pin));

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        resp_set_json_error(resp, 500, "Out Of Memory", NULL);
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "ok", true);
    yyjson_mut_obj_add_strcpy(doc, root, "token", (cfg && cfg->token[0]) ? cfg->token : "");
    yyjson_mut_obj_add_strcpy(doc, root, "name", (cfg && cfg->host_name[0]) ? cfg->host_name : "Computer");
    yyjson_mut_obj_add_str(doc, root, "platform", fc_host_platform_str());
    if (pin[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, root, "pin", pin);
    }
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    for (size_t i = 0u; i < url_count; i++) {
        yyjson_mut_arr_add_strcpy(doc, arr, urls[i]);
    }
    yyjson_mut_obj_add_val(doc, root, "urls", arr);

    size_t len = 0u;
    char *json = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    if (!json) {
        resp_set_json_error(resp, 500, "Out Of Memory", NULL);
        return;
    }
    resp->status = 200;
    snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
    snprintf(resp->extra_headers, sizeof(resp->extra_headers), "Cache-Control: no-store\r\n");
    resp->body = (uint8_t *)json;
    resp->body_len = len;
    resp->owns_body = true;
}

#ifndef _WIN32
static _Atomic bool g_relay_restart_pending = false;

static void *deferred_relay_restart_thread(void *arg) {
    (void)arg;
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 150000000L; /* 150 ms so HTTP 200 flushes before restart */
    (void)nanosleep(&ts, NULL);
#ifdef __APPLE__
    char target[64];
    (void)snprintf(target, sizeof(target), "gui/%u/com.fastcontrol", (unsigned)getuid());
    char *const argv[] = {
        (char *)"/bin/launchctl",
        (char *)"kickstart",
        (char *)"-k",
        target,
        NULL
    };
    pid_t child = 0;
    if (posix_spawn(&child, "/bin/launchctl", NULL, NULL, argv, environ) == 0 && child > 0) {
        int st = 0;
        if (waitpid(child, &st, 0) > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            return NULL;
        }
    }
#endif
    (void)kill(getpid(), SIGTERM);
    return NULL;
}
#endif

static void handle_relay_restart_post(HttpResponse *resp) {
#ifdef _WIN32
    resp_set_json_error(resp, 501, "Restart Not Needed On Windows", NULL);
#else
    if (!atomic_exchange(&g_relay_restart_pending, true)) {
        pthread_t tid;
        if (pthread_create(&tid, NULL, deferred_relay_restart_thread, NULL) == 0) {
            (void)pthread_detach(tid);
        } else {
            atomic_store(&g_relay_restart_pending, false);
            resp_set_json_error(resp, 500, "Could Not Schedule Restart", NULL);
            return;
        }
    }
    const char *ok_json = "{\"ok\":true,\"restarting\":true}";
    size_t jlen = strlen(ok_json);
    char *copy = (char *)malloc(jlen + 1u);
    if (!copy) {
        resp_set_json_error(resp, 500, "Out Of Memory", NULL);
        return;
    }
    memcpy(copy, ok_json, jlen + 1u);
    resp->status = 200;
    snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
    snprintf(resp->extra_headers, sizeof(resp->extra_headers), "Cache-Control: no-store\r\n");
    resp->body = (uint8_t *)copy;
    resp->body_len = jlen;
    resp->owns_body = true;
#endif
}

static bool is_api_cors_route(const char *path) {
    return strcmp(path, "/auth") == 0 ||
           strcmp(path, "/pairing") == 0 ||
           strcmp(path, "/api/pair/code") == 0 ||
           strcmp(path, "/api/pair/exchange") == 0 ||
           strcmp(path, "/api/relay/restart") == 0 ||
           strcmp(path, "/usage") == 0 ||
           strcmp(path, "/image") == 0 ||
           strcmp(path, "/audio") == 0 ||
           strcmp(path, "/file") == 0 ||
           strcmp(path, "/upload") == 0 ||
           strcmp(path, "/transcribe") == 0 ||
           strcmp(path, "/speech/install") == 0 ||
           strcmp(path, "/api/control-panel") == 0 ||
           strcmp(path, "/api/control-panel/settings") == 0 ||
           strcmp(path, "/api/screen/bootstrap") == 0 ||
           strcmp(path, "/api/screen/session") == 0 ||
           strcmp(path, "/api/screen/devices/revoke") == 0 ||
           strcmp(path, "/api/screen/windows") == 0 ||
           strcmp(path, "/api/screen/focus") == 0 ||
           strcmp(path, "/api/clipboard") == 0 ||
           strcmp(path, "/api/voice/task") == 0 ||
           strcmp(path, "/api/voice/stop") == 0 ||
           strcmp(path, "/api/voice/dictate") == 0 ||
           strcmp(path, "/api/gui/status") == 0 ||
           strcmp(path, "/api/gui/displays") == 0 ||
           strcmp(path, "/api/gui/windows") == 0 ||
           strcmp(path, "/api/gui/screenshot") == 0 ||
           strcmp(path, "/api/gui/ax") == 0 ||
           strcmp(path, "/api/gui/ocr") == 0 ||
           strcmp(path, "/api/gui/inspect") == 0 ||
           strcmp(path, "/api/gui/observe") == 0 ||
           strcmp(path, "/api/gui/act") == 0 ||
           strcmp(path, "/api/gui/wait") == 0;
}

/* Pre-body HTTP method validation (P1 #1) so wrong methods never buffer 25 MiB. */
static bool validate_api_method(const char *path, const char *method, const char **out_allow, const char **out_msg, bool *out_json_err) {
    *out_allow = NULL;
    *out_msg = NULL;
    *out_json_err = false;

    if (strcmp(path, "/auth") == 0) {
        return true;
    }
    if (strcmp(path, "/pairing") == 0) {
        if (strcmp(method, "GET") != 0) {
            *out_allow = "GET";
            *out_msg = "GET required";
            return false;
        }
        return true;
    }
    if (strcmp(path, "/usage") == 0 ||
        strcmp(path, "/api/control-panel") == 0 ||
        strcmp(path, "/api/screen/windows") == 0 ||
        strcmp(path, "/api/gui/status") == 0 ||
        strcmp(path, "/api/gui/displays") == 0 ||
        strcmp(path, "/api/gui/windows") == 0 ||
        strcmp(path, "/api/gui/screenshot") == 0 ||
        strcmp(path, "/api/gui/ax") == 0 ||
        strcmp(path, "/api/gui/ocr") == 0 ||
        strcmp(path, "/api/gui/inspect") == 0) {
        if (strcmp(method, "GET") != 0) {
            *out_allow = "GET";
            *out_msg = "Use GET";
            *out_json_err = (strncmp(path, "/api/", 5) == 0);
            return false;
        }
        return true;
    }
    if (strcmp(path, "/image") == 0) {
        if (strcmp(method, "GET") != 0) {
            *out_allow = "GET";
            *out_msg = "Use GET";
            return false;
        }
        return true;
    }
    if (strcmp(path, "/audio") == 0 || strcmp(path, "/file") == 0) {
        if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
            *out_allow = "GET, HEAD";
            *out_msg = "Use GET Or HEAD";
            return false;
        }
        return true;
    }
    if (strcmp(path, "/upload") == 0) {
        if (strcmp(method, "POST") != 0) {
            *out_allow = "POST";
            *out_msg = "POST a file";
            return false;
        }
        return true;
    }
    if (strcmp(path, "/api/control-panel/settings") == 0 ||
        strcmp(path, "/api/pair/code") == 0 ||
        strcmp(path, "/api/pair/exchange") == 0 ||
        strcmp(path, "/api/relay/restart") == 0 ||
        strcmp(path, "/api/screen/bootstrap") == 0 ||
        strcmp(path, "/api/screen/devices/revoke") == 0 ||
        strcmp(path, "/api/screen/focus") == 0 ||
        strcmp(path, "/api/clipboard") == 0 ||
        strcmp(path, "/api/voice/task") == 0 ||
        strcmp(path, "/api/voice/stop") == 0 ||
        strcmp(path, "/api/voice/dictate") == 0 ||
        strcmp(path, "/api/gui/observe") == 0 ||
        strcmp(path, "/api/gui/act") == 0 ||
        strcmp(path, "/api/gui/wait") == 0) {
        if (strcmp(method, "POST") != 0) {
            *out_allow = "POST";
            *out_msg = "Use POST";
            *out_json_err = true;
            return false;
        }
        return true;
    }
    if (strcmp(path, "/api/screen/session") == 0) {
        if (strcmp(method, "DELETE") != 0) {
            *out_allow = "DELETE";
            *out_msg = "Use DELETE";
            *out_json_err = true;
            return false;
        }
        return true;
    }
    if (strcmp(path, "/transcribe") == 0 || strcmp(path, "/speech/install") == 0) {
        if (strcmp(method, "GET") != 0 && strcmp(method, "POST") != 0) {
            *out_allow = "GET, POST";
            *out_msg = "Use GET Or POST";
            *out_json_err = true;
            return false;
        }
        return true;
    }
    return true;
}

static void resp_set_json_error(HttpResponse *resp, int status, const char *msg, const char *allow) {
    resp->status = status;
    resp->file_fd = -1;
    resp->is_streaming_file = false;
    snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
    if (allow) {
        snprintf(resp->extra_headers, sizeof(resp->extra_headers), "Allow: %s\r\n", allow);
    } else {
        resp->extra_headers[0] = '\0';
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        resp->body = NULL;
        resp->body_len = 0;
        resp->owns_body = false;
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "error", msg ? msg : "Error");
    size_t len = 0;
    char *s = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    resp->body = (uint8_t *)s;
    resp->body_len = s ? len : 0;
    resp->owns_body = (s != NULL);
}

static void compact_io_buf(StrBuf *io_buf, size_t *io_pos) {
    if (*io_pos == 0) {
        return;
    }
    size_t rem = (io_buf->len > *io_pos) ? (io_buf->len - *io_pos) : 0;
    if (rem > 0 && io_buf->data) {
        memmove(io_buf->data, io_buf->data + *io_pos, rem);
    }
    io_buf->len = rem;
    if (io_buf->data) {
        io_buf->data[rem] = '\0';
    }
    *io_pos = 0;
}

static bool write_all_http_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t pos = 0u;
    while (pos < len) {
        ssize_t n = write(fd, p + pos, len - pos);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        pos += (size_t)n;
    }
    return true;
}

static int open_voice_upload_temp_file(Hub *hub, char out_path[768]) {
    out_path[0] = '\0';
    const RelayConfig *cfg = hub ? hub_config(hub) : NULL;
    const char *home = (cfg && cfg->home_dir[0]) ? cfg->home_dir : NULL;
#ifdef _WIN32
    if (!home || !home[0]) home = getenv("USERPROFILE");
    if (!home || !home[0]) home = getenv("HOME");
    if (!home || !home[0]) home = getenv("TEMP");
    if (!home || !home[0]) home = ".";
#else
    if (!home || !home[0]) home = getenv("HOME");
    if (!home || !home[0]) home = "/tmp";
#endif

    char fc_dir[640];
    snprintf(fc_dir, sizeof(fc_dir), "%s/.fastcontrol", home);
    (void)mkdir(fc_dir, 0700);
    char voice_dir[680];
    snprintf(voice_dir, sizeof(voice_dir), "%s/.fastcontrol/voice", home);
    (void)mkdir(voice_dir, 0700);

    char uuid_str[37];
    random_uuid(uuid_str);
    int n = snprintf(out_path, 768, "%s/recording-http-%s.tmp", voice_dir, uuid_str);
    if (n <= 0 || (size_t)n >= 768u) {
        out_path[0] = '\0';
        return -1;
    }
    int fd = open(out_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_BINARY, 0600);
    if (fd < 0) {
        out_path[0] = '\0';
        return -1;
    }
    return fd;
}

static bool read_chunked_body(
    HttpServer *srv,
    int fd,
    SSL *ssl,
    StrBuf *io_buf,
    size_t *io_pos,
    StrBuf *body_out,
    int out_fd,
    size_t *out_written,
    size_t max_body_bytes,
    int read_timeout_ms,
    bool *too_large
) {
    *too_large = false;
    if (out_written) *out_written = 0u;
    compact_io_buf(io_buf, io_pos);
    size_t total_wire = io_buf->len;
    size_t cur_body_len = 0u;
    size_t max_wire_bytes = (max_body_bytes > MAX_UPLOAD_BYTES)
        ? (max_body_bytes + 8u * 1024u * 1024u)
        : MAX_CHUNKED_WIRE_BYTES;

    for (;;) {
        if (atomic_load_explicit(&srv->stop_flag, memory_order_acquire) != 0 ||
            hub_stopping(srv->hub)) {
            return false;
        }
        /* Locate chunk-size line ending in \r\n */
        char *crlf = NULL;
        for (;;) {
            if (io_buf->data && io_buf->len > *io_pos) {
                char *p = io_buf->data + *io_pos;
                size_t rem = io_buf->len - *io_pos;
                for (size_t i = 0; i + 1 < rem; i++) {
                    if (p[i] == '\r' && p[i + 1] == '\n') {
                        crlf = p + i;
                        break;
                    }
                }
            }
            if (crlf) {
                break;
            }
            if (io_buf->len - *io_pos > 1024u) {
                return false;
            }
            if (total_wire >= max_wire_bytes) {
                *too_large = true;
                return false;
            }
            uint8_t tmp[8192];
            ssize_t n = conn_read_some_timeout(fd, ssl, tmp, sizeof(tmp), read_timeout_ms);
            if (n <= 0) {
                return false;
            }
            if ((size_t)n > max_wire_bytes - total_wire) {
                *too_large = true;
                return false;
            }
            total_wire += (size_t)n;
            if (!strbuf_append(io_buf, tmp, (size_t)n)) {
                return false;
            }
        }

        char size_line[64];
        size_t slen = (size_t)(crlf - (io_buf->data + *io_pos));
        if (slen == 0 || slen >= sizeof(size_line)) {
            return false;
        }
        memcpy(size_line, io_buf->data + *io_pos, slen);
        size_line[slen] = '\0';
        *io_pos = (size_t)((crlf + 2) - io_buf->data);

        /* Strip optional chunk extension (;...) and validate hex digits strictly */
        char *semi = strchr(size_line, ';');
        if (semi) {
            *semi = '\0';
        }
        size_t hex_len = strlen(size_line);
        while (hex_len > 0 && (size_line[hex_len - 1] == ' ' || size_line[hex_len - 1] == '\t')) {
            size_line[--hex_len] = '\0';
        }
        if (hex_len == 0) {
            return false;
        }
        for (size_t i = 0; i < hex_len; i++) {
            if (!isxdigit((unsigned char)size_line[i])) {
                return false;
            }
        }

        char *endp = NULL;
        errno = 0;
        unsigned long long chunk_len = strtoull(size_line, &endp, 16);
        if (errno != 0 || endp != size_line + hex_len) {
            return false;
        }
        if (chunk_len == 0) {
            /* Consume all CRLF-terminated trailer lines until an empty CRLF line,
               bounded by max_wire_bytes and MAX_HDR_BYTES. */
            size_t trailer_bytes = 0;
            for (;;) {
                if (atomic_load_explicit(&srv->stop_flag, memory_order_acquire) != 0 ||
                    hub_stopping(srv->hub)) {
                    return false;
                }
                char *tcrlf = NULL;
                for (;;) {
                    if (io_buf->data && io_buf->len > *io_pos) {
                        char *p = io_buf->data + *io_pos;
                        size_t rem = io_buf->len - *io_pos;
                        for (size_t i = 0; i + 1 < rem; i++) {
                            if (p[i] == '\r' && p[i + 1] == '\n') {
                                tcrlf = p + i;
                                break;
                            }
                        }
                    }
                    if (tcrlf) {
                        break;
                    }
                    if (io_buf->len - *io_pos > 8192u) {
                        return false;
                    }
                    if (total_wire >= max_wire_bytes) {
                        *too_large = true;
                        return false;
                    }
                    uint8_t tmp[1024];
                    ssize_t n = conn_read_some_timeout(fd, ssl, tmp, sizeof(tmp), 10000);
                    if (n <= 0) {
                        return false;
                    }
                    if ((size_t)n > max_wire_bytes - total_wire) {
                        *too_large = true;
                        return false;
                    }
                    total_wire += (size_t)n;
                    if (!strbuf_append(io_buf, tmp, (size_t)n)) {
                        return false;
                    }
                }
                size_t tlen = (size_t)(tcrlf - (io_buf->data + *io_pos));
                *io_pos = (size_t)((tcrlf + 2) - io_buf->data);
                if (tlen == 0) {
                    compact_io_buf(io_buf, io_pos);
                    return true;
                }
                trailer_bytes += tlen + 2u;
                if (trailer_bytes > MAX_HDR_BYTES) {
                    *too_large = true;
                    return false;
                }
                compact_io_buf(io_buf, io_pos);
            }
        }

        /* Overflow-safe payload size bound check */
        if (cur_body_len > max_body_bytes ||
            chunk_len > (unsigned long long)(max_body_bytes - cur_body_len)) {
            *too_large = true;
            return false;
        }

        size_t need = (size_t)chunk_len + 2u;
        while (io_buf->len - *io_pos < need) {
            if (atomic_load_explicit(&srv->stop_flag, memory_order_acquire) != 0 ||
                hub_stopping(srv->hub)) {
                return false;
            }
            if (total_wire >= max_wire_bytes) {
                *too_large = true;
                return false;
            }
            uint8_t tmp[16384];
            ssize_t n = conn_read_some_timeout(fd, ssl, tmp, sizeof(tmp), read_timeout_ms);
            if (n <= 0) {
                return false;
            }
            if ((size_t)n > max_wire_bytes - total_wire) {
                *too_large = true;
                return false;
            }
            total_wire += (size_t)n;
            if (!strbuf_append(io_buf, tmp, (size_t)n)) {
                return false;
            }
        }
        if (out_fd >= 0) {
            if (!write_all_http_fd(out_fd, io_buf->data + *io_pos, (size_t)chunk_len)) {
                return false;
            }
        } else {
            if (!strbuf_append(body_out, io_buf->data + *io_pos, (size_t)chunk_len)) {
                return false;
            }
        }
        cur_body_len += (size_t)chunk_len;
        if (out_written) *out_written = cur_body_len;
        *io_pos += (size_t)chunk_len;
        if (io_buf->data[*io_pos] != '\r' || io_buf->data[*io_pos + 1] != '\n') {
            return false;
        }
        *io_pos += 2;
        compact_io_buf(io_buf, io_pos);
    }
}

static void *conn_worker_main(void *arg) {
    ConnJob *job = (ConnJob *)arg;
    HttpServer *srv = job->srv;
    int fd = job->fd;
    bool use_tls = job->use_tls;
    size_t slot_idx = job->slot_idx;
    free(job);

    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

    struct timeval tv;
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    SSL *ssl = NULL;
    if (use_tls && srv->tls_ctx) {
        SSL_CTX *sctx = (SSL_CTX *)tls_acquire_ssl_ctx(srv->tls_ctx);
        if (!sctx) {
            goto done;
        }
        ssl = SSL_new(sctx);
        SSL_CTX_free(sctx);
        if (!ssl) {
            goto done;
        }
#ifdef _WIN32
        SSL_set_fd(ssl, (int)fc_win_fd_to_socket(fd));
#else
        SSL_set_fd(ssl, fd);
#endif
        uint64_t hs_deadline = monotonic_ms() + HEADER_READ_DEADLINE_MS;
        for (;;) {
            int ar = SSL_accept(ssl);
            if (ar == 1) {
                break;
            }
            int err = SSL_get_error(ssl, ar);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                uint64_t now = monotonic_ms();
                if (now >= hs_deadline || atomic_load_explicit(&srv->stop_flag, memory_order_acquire) != 0) {
                    goto done;
                }
                int rem_ms = (int)(hs_deadline - now);
                if (!poll_wait_fd(fd, (err == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT, rem_ms)) {
                    goto done;
                }
                continue;
            }
            goto done;
        }
    }

    StrBuf io_buf;
    strbuf_init(&io_buf);

    for (;;) {
        if (atomic_load_explicit(&srv->stop_flag, memory_order_acquire) != 0 ||
            hub_stopping(srv->hub)) {
            break;
        }

        /* Read HTTP headers bounded to 64 KiB and 10s total deadline (P2 #4) */
        size_t hdr_end_pos = 0;
        bool found_hdr = false;
        uint64_t hdr_deadline = monotonic_ms() + HEADER_READ_DEADLINE_MS;
        for (;;) {
            if (io_buf.data && io_buf.len >= 4) {
                for (size_t i = 0; i + 3 < io_buf.len; i++) {
                    if (io_buf.data[i] == '\r' && io_buf.data[i + 1] == '\n' &&
                        io_buf.data[i + 2] == '\r' && io_buf.data[i + 3] == '\n') {
                        hdr_end_pos = i;
                        found_hdr = true;
                        break;
                    }
                }
            }
            if (found_hdr) {
                break;
            }
            if (io_buf.len >= MAX_HDR_BYTES) {
                HttpResponse err_resp;
                resp_init(&err_resp);
                resp_set_plain(&err_resp, 431, "Request Header Fields Too Large");
                (void)send_http_response(srv, fd, ssl, NULL, &err_resp, NULL, false);
                resp_cleanup(&err_resp);
                break;
            }
            uint64_t now = monotonic_ms();
            if (now >= hdr_deadline || atomic_load_explicit(&srv->stop_flag, memory_order_acquire) != 0) {
                break;
            }
            int rem_ms = (int)(hdr_deadline - now);
            uint8_t tmp[4096];
            ssize_t n = conn_read_some_timeout(fd, ssl, tmp, sizeof(tmp), rem_ms);
            if (n <= 0) {
                break;
            }
            if (!strbuf_append(&io_buf, tmp, (size_t)n)) {
                break;
            }
        }

        if (!found_hdr) {
            break;
        }

        /* Parse request line and headers */
        HttpRequest req;
        memset(&req, 0, sizeof(req));

        size_t line_end = 0;
        while (line_end < hdr_end_pos &&
               !(io_buf.data[line_end] == '\r' && io_buf.data[line_end + 1] == '\n')) {
            line_end++;
        }
        if (line_end == 0) {
            break;
        }

        char req_line[8192];
        if (line_end >= sizeof(req_line)) {
            HttpResponse err_resp;
            resp_init(&err_resp);
            resp_set_plain(&err_resp, 414, "URI Too Long");
            (void)send_http_response(srv, fd, ssl, NULL, &err_resp, NULL, false);
            resp_cleanup(&err_resp);
            break;
        }
        memcpy(req_line, io_buf.data, line_end);
        req_line[line_end] = '\0';

        char *sp1 = strchr(req_line, ' ');
        if (!sp1) {
            break;
        }
        *sp1 = '\0';
        char *target = sp1 + 1;
        char *sp2 = strchr(target, ' ');
        if (!sp2) {
            break;
        }
        *sp2 = '\0';
        char *version = sp2 + 1;

        snprintf(req.method, sizeof(req.method), "%s", req_line);
        char *qmark = strchr(target, '?');
        if (qmark) {
            *qmark = '\0';
            if (strlen(qmark + 1) >= sizeof(req.query)) {
                HttpResponse err_resp;
                resp_init(&err_resp);
                resp_set_plain(&err_resp, 414, "URI Too Long");
                (void)send_http_response(srv, fd, ssl, NULL, &err_resp, NULL, false);
                resp_cleanup(&err_resp);
                break;
            }
            snprintf(req.query, sizeof(req.query), "%s", qmark + 1);
        }
        if (strlen(target) >= sizeof(req.path)) {
            HttpResponse err_resp;
            resp_init(&err_resp);
            resp_set_plain(&err_resp, 414, "URI Too Long");
            (void)send_http_response(srv, fd, ssl, NULL, &err_resp, NULL, false);
            resp_cleanup(&err_resp);
            break;
        }
        snprintf(req.path, sizeof(req.path), "%s", target);

        bool bad_request = (req.method[0] == '\0' || req.path[0] != '/');
        bool keep_alive = (strcmp(version, "HTTP/1.1") == 0);
        bool has_content_length = false;
        size_t content_length = 0;
        bool has_transfer_encoding = false;
        bool is_chunked = false;
        bool expect_continue = false;
        bool upgrade_ws = false;
        char ws_key[128];
        ws_key[0] = '\0';
        char ws_extensions[512];
        ws_extensions[0] = '\0';

        size_t pos = line_end + 2;
        while (pos < hdr_end_pos) {
            size_t eol = pos;
            while (eol + 1 <= hdr_end_pos &&
                   !(io_buf.data[eol] == '\r' && io_buf.data[eol + 1] == '\n')) {
                eol++;
            }
            size_t hlen = eol - pos;
            if (hlen > 0) {
                const char *hline = io_buf.data + pos;
                const char *colon = (const char *)memchr(hline, ':', hlen);
                if (colon) {
                    size_t nlen = (size_t)(colon - hline);
                    const char *val = colon + 1;
                    size_t vlen = hlen - nlen - 1;
                    while (vlen > 0 && (*val == ' ' || *val == '\t')) {
                        val++;
                        vlen--;
                    }
                    while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) {
                        vlen--;
                    }

                    char vbuf[4096];
                    size_t vcopy = vlen < sizeof(vbuf) - 1 ? vlen : sizeof(vbuf) - 1;
                    memcpy(vbuf, val, vcopy);
                    vbuf[vcopy] = '\0';

                    if (nlen == 13 && strncasecmp(hline, "Authorization", 13) == 0) {
                        snprintf(req.auth_header, sizeof(req.auth_header), "%s", vbuf);
                    } else if (nlen == 6 && strncasecmp(hline, "Origin", 6) == 0) {
                        sanitize_header_value(vbuf, req.origin, sizeof(req.origin));
                    } else if (nlen == 12 && strncasecmp(hline, "Content-Type", 12) == 0) {
                        snprintf(req.content_type, sizeof(req.content_type), "%s", vbuf);
                    } else if (nlen == 11 && strncasecmp(hline, "X-File-Name", 11) == 0) {
                        snprintf(req.x_file_name, sizeof(req.x_file_name), "%s", vbuf);
                    } else if (nlen == 5 && strncasecmp(hline, "Range", 5) == 0) {
                        snprintf(req.range_header, sizeof(req.range_header), "%s", vbuf);
                    } else if (nlen == 8 && strncasecmp(hline, "If-Range", 8) == 0) {
                        snprintf(req.if_range_header, sizeof(req.if_range_header), "%s", vbuf);
                    } else if (nlen == 13 && strncasecmp(hline, "If-None-Match", 13) == 0) {
                        sanitize_header_value(vbuf, req.if_none_match, sizeof(req.if_none_match));
                    } else if (nlen == 14 && strncasecmp(hline, "Content-Length", 14) == 0) {
                        size_t parsed_cl = 0;
                        if (!parse_strict_content_length(vbuf, &parsed_cl)) {
                            bad_request = true;
                        } else if (has_content_length && parsed_cl != content_length) {
                            bad_request = true;
                        } else {
                            has_content_length = true;
                            content_length = parsed_cl;
                        }
                    } else if (nlen == 17 && strncasecmp(hline, "Transfer-Encoding", 17) == 0) {
                        has_transfer_encoding = true;
                        if (strcasecmp(vbuf, "chunked") == 0) {
                            is_chunked = true;
                        } else {
                            bad_request = true;
                        }
                    } else if (nlen == 10 && strncasecmp(hline, "Connection", 10) == 0) {
                        if (str_contains_ci(vbuf, "close")) {
                            keep_alive = false;
                        } else if (str_contains_ci(vbuf, "keep-alive")) {
                            keep_alive = true;
                        }
                    } else if (nlen == 7 && strncasecmp(hline, "Upgrade", 7) == 0) {
                        if (str_contains_ci(vbuf, "websocket")) {
                            upgrade_ws = true;
                        }
                    } else if (nlen == 17 && strncasecmp(hline, "Sec-WebSocket-Key", 17) == 0) {
                        snprintf(ws_key, sizeof(ws_key), "%s", vbuf);
                    } else if (nlen == 24 && strncasecmp(hline, "Sec-WebSocket-Extensions", 24) == 0) {
                        if (ws_extensions[0] != '\0') {
                            size_t cur_ext = strlen(ws_extensions);
                            if (cur_ext + 2u < sizeof(ws_extensions)) {
                                snprintf(ws_extensions + cur_ext, sizeof(ws_extensions) - cur_ext, ", %s", vbuf);
                            }
                        } else {
                            snprintf(ws_extensions, sizeof(ws_extensions), "%s", vbuf);
                        }
                    } else if (nlen == 6 && strncasecmp(hline, "Expect", 6) == 0) {
                        if (str_contains_ci(vbuf, "100-continue")) {
                            expect_continue = true;
                        }
                    }
                } else {
                    bad_request = true;
                }
            }
            if (eol + 2 > hdr_end_pos) {
                break;
            }
            pos = eol + 2;
        }

        /* Reject conflicting Content-Length + Transfer-Encoding (P2 #2) */
        if (has_content_length && has_transfer_encoding) {
            bad_request = true;
        }

        size_t body_offset = hdr_end_pos + 4;
        bool api_route = is_api_cors_route(req.path);
        char cors_hdrs[1024];
        cors_hdrs[0] = '\0';
        if (api_route && req.origin[0] != '\0') {
            snprintf(cors_hdrs, sizeof(cors_hdrs),
                     "Access-Control-Allow-Origin: %s\r\n"
                     "Access-Control-Expose-Headers: ETag, X-FC-Snapshot-Id, X-FC-Frame-Hash, "
                     "X-FC-Perceptual-Hash, X-FC-Changed-Pct, X-FC-Origin-X, X-FC-Origin-Y, "
                     "X-FC-Source-W, X-FC-Source-H, X-FC-Image-W, X-FC-Image-H, X-FC-Dpi-Scale, "
                     "X-FC-Window-Id, X-FC-Display-Id, X-FC-Cursor-X, X-FC-Cursor-Y\r\n"
                     "Vary: Origin\r\n",
                     req.origin);
        }

        if (bad_request) {
            HttpResponse resp;
            resp_init(&resp);
            resp_set_plain(&resp, 400, "Bad Request");
            (void)send_http_response(srv, fd, ssl, &req, &resp, api_route ? cors_hdrs : NULL, false);
            resp_cleanup(&resp);
            break;
        }

        /* Handle WebSocket upgrade on /ws (checks auth before reading any payload) */
        if (strcmp(req.path, "/ws") == 0) {
            if (!check_auth(srv->hub, &req)) {
                HttpResponse resp;
                resp_init(&resp);
                resp_set_plain(&resp, 401, "bad token");
                (void)send_http_response(srv, fd, ssl, &req, &resp, NULL, false);
                resp_cleanup(&resp);
                break;
            }
            if (!upgrade_ws || ws_key[0] == '\0') {
                HttpResponse resp;
                resp_init(&resp);
                resp_set_plain(&resp, 400, "WebSocket Upgrade Required");
                (void)send_http_response(srv, fd, ssl, &req, &resp, NULL, false);
                resp_cleanup(&resp);
                break;
            }

            char ev_param[16];
            bool events_only = query_get(req.query, "events", ev_param, sizeof(ev_param)) &&
                               strcmp(ev_param, "1") == 0;

            const uint8_t *leftover = (io_buf.len > body_offset) ? (const uint8_t *)(io_buf.data + body_offset) : NULL;
            size_t leftover_len = (io_buf.len > body_offset) ? (io_buf.len - body_offset) : 0;

            struct timeval zero_tv = {0, 0};
            (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &zero_tv, sizeof(zero_tv));
            (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &zero_tv, sizeof(zero_tv));

            ws_serve_connection_ex(
                srv->hub, fd, (void *)ssl, ws_key, ws_extensions, events_only,
                leftover, leftover_len, &srv->stop_flag
            );
            break;
        }

        /* CORS preflight OPTIONS (never needs body) */
        if (api_route && strcmp(req.method, "OPTIONS") == 0) {
            HttpResponse resp;
            resp_init(&resp);
            resp.status = 204;
            snprintf(resp.extra_headers, sizeof(resp.extra_headers),
                     "Access-Control-Allow-Methods: GET, HEAD, POST, DELETE, OPTIONS\r\n"
                     "Access-Control-Allow-Headers: Authorization, Content-Type, X-File-Name, Range, If-Range, If-None-Match\r\n"
                     "Access-Control-Allow-Private-Network: true\r\n"
                     "Access-Control-Max-Age: 600\r\n");
            bool has_unconsumed = (has_content_length && content_length > 0) || is_chunked;
            bool ok = send_http_response(srv, fd, ssl, &req, &resp, cors_hdrs, keep_alive && !has_unconsumed);
            resp_cleanup(&resp);
            if (!ok || !keep_alive || has_unconsumed) {
                break;
            }
            size_t rem = (io_buf.len > body_offset) ? (io_buf.len - body_offset) : 0;
            if (rem > 0) memmove(io_buf.data, io_buf.data + body_offset, rem);
            io_buf.len = rem;
            if (io_buf.data) io_buf.data[rem] = '\0';
            continue;
        }

        /* P1 #1: Auth and HTTP method validation BEFORE reading any request body */
        bool is_pair_exchange = (strcmp(req.path, "/api/pair/exchange") == 0);
        if (api_route) {
            if (!is_pair_exchange && !check_auth(srv->hub, &req)) {
                HttpResponse resp;
                resp_init(&resp);
                resp_set_plain(&resp, 401, "bad token");
                bool has_unconsumed = (has_content_length && content_length > 0) || is_chunked;
                bool ok = send_http_response(srv, fd, ssl, &req, &resp, cors_hdrs, keep_alive && !has_unconsumed);
                resp_cleanup(&resp);
                if (!ok || !keep_alive || has_unconsumed) {
                    break;
                }
                size_t rem = (io_buf.len > body_offset) ? (io_buf.len - body_offset) : 0;
                if (rem > 0) memmove(io_buf.data, io_buf.data + body_offset, rem);
                io_buf.len = rem;
                if (io_buf.data) io_buf.data[rem] = '\0';
                continue;
            }
            const char *allow = NULL;
            const char *merr = NULL;
            bool is_json_err = false;
            if (!validate_api_method(req.path, req.method, &allow, &merr, &is_json_err)) {
                HttpResponse resp;
                resp_init(&resp);
                if (is_json_err) {
                    resp_set_json_error(&resp, 405, merr, allow);
                } else {
                    resp_set_plain(&resp, 405, merr);
                    if (allow) {
                        snprintf(resp.extra_headers, sizeof(resp.extra_headers), "Allow: %s\r\n", allow);
                    }
                }
                bool has_unconsumed = (has_content_length && content_length > 0) || is_chunked;
                bool ok = send_http_response(srv, fd, ssl, &req, &resp, cors_hdrs, keep_alive && !has_unconsumed);
                resp_cleanup(&resp);
                if (!ok || !keep_alive || has_unconsumed) {
                    break;
                }
                size_t rem = (io_buf.len > body_offset) ? (io_buf.len - body_offset) : 0;
                if (rem > 0) memmove(io_buf.data, io_buf.data + body_offset, rem);
                io_buf.len = rem;
                if (io_buf.data) io_buf.data[rem] = '\0';
                continue;
            }
        } else {
            if (strcmp(req.method, "GET") != 0 && strcmp(req.method, "HEAD") != 0) {
                HttpResponse resp;
                resp_init(&resp);
                resp_set_plain(&resp, 405, "Use GET Or HEAD");
                snprintf(resp.extra_headers, sizeof(resp.extra_headers), "Allow: GET, HEAD\r\n");
                (void)send_http_response(srv, fd, ssl, &req, &resp, NULL, false);
                resp_cleanup(&resp);
                break;
            }
        }

        /* /transcribe and /api/voice/dictate stream up to 128 MiB directly to an O_CLOEXEC 0600
           temp file (zero 128 MiB heap StrBuf spike). */
        bool is_transcribe = (strcmp(req.path, "/transcribe") == 0 ||
                              strcmp(req.path, "/api/voice/dictate") == 0);
        bool is_gui = (strncmp(req.path, "/api/gui/", 9) == 0);
        size_t max_body_bytes = is_pair_exchange ? 1024u :
            (is_gui ? FC_GUI_MAX_BODY_BYTES :
            (is_transcribe ? MAX_TRANSCRIBE_BYTES : MAX_UPLOAD_BYTES));
        const char *too_large_msg = is_transcribe
            ? "Recording Must Be Smaller Than 128 MB"
            : (is_gui ? "Request Body Too Large" : "File Must Be Smaller Than 25 MB");

        if (has_content_length && content_length > max_body_bytes) {
            HttpResponse resp;
            resp_init(&resp);
            if (is_transcribe || is_gui) {
                resp_set_json_error(&resp, 413, too_large_msg, NULL);
            } else {
                resp_set_plain(&resp, 413, too_large_msg);
            }
            (void)send_http_response(srv, fd, ssl, &req, &resp, api_route ? cors_hdrs : NULL, false);
            resp_cleanup(&resp);
            brief_drain_before_close(fd, ssl);
            break;
        }

        /* Read request body only AFTER auth + method + size checks pass */
        StrBuf body_buf;
        strbuf_init(&body_buf);
        size_t next_req_offset = body_offset;
        bool stream_to_disk = is_transcribe && (strcmp(req.method, "POST") == 0) &&
                              (is_chunked || (has_content_length && content_length > 0));
        int body_tmp_fd = -1;

        if (expect_continue && (has_content_length || is_chunked)) {
            const char *cont = "HTTP/1.1 100 Continue\r\n\r\n";
            if (!conn_write_all(fd, ssl, cont, strlen(cont))) {
                strbuf_free(&body_buf);
                break;
            }
        }

        int body_read_timeout_sec = is_transcribe ? 120 : 30;
        int body_read_timeout_ms = is_transcribe ? 120000 : 30000;

        if (stream_to_disk) {
            body_tmp_fd = open_voice_upload_temp_file(srv->hub, req.body_file_path);
            if (body_tmp_fd < 0) {
                HttpResponse resp;
                resp_init(&resp);
                resp_set_json_error(&resp, 500, "Could Not Save Recording", NULL);
                (void)send_http_response(srv, fd, ssl, &req, &resp, api_route ? cors_hdrs : NULL, false);
                resp_cleanup(&resp);
                strbuf_free(&body_buf);
                break;
            }
        }

        if (is_chunked) {
            struct timeval body_tv;
            body_tv.tv_sec = body_read_timeout_sec;
            body_tv.tv_usec = 0;
            (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &body_tv, sizeof(body_tv));
            bool too_large = false;
            size_t chunk_written = 0u;
            bool ok_chunk = read_chunked_body(
                srv, fd, ssl, &io_buf, &next_req_offset, &body_buf,
                body_tmp_fd, &chunk_written, max_body_bytes, body_read_timeout_ms, &too_large
            );
            if (body_tmp_fd >= 0) {
                if (close(body_tmp_fd) != 0) ok_chunk = false;
                body_tmp_fd = -1;
            }
            if (!ok_chunk) {
                if (req.body_file_path[0] != '\0') {
                    unlink(req.body_file_path);
                    req.body_file_path[0] = '\0';
                }
                if (too_large) {
                    HttpResponse resp;
                    resp_init(&resp);
                    if (is_transcribe) {
                        resp_set_json_error(&resp, 413, too_large_msg, NULL);
                    } else {
                        resp_set_plain(&resp, 413, too_large_msg);
                    }
                    (void)send_http_response(srv, fd, ssl, &req, &resp, api_route ? cors_hdrs : NULL, false);
                    resp_cleanup(&resp);
                    brief_drain_before_close(fd, ssl);
                }
                strbuf_free(&body_buf);
                break;
            }
            req.body = stream_to_disk ? NULL : (const uint8_t *)body_buf.data;
            req.body_len = stream_to_disk ? chunk_written : body_buf.len;
        } else if (has_content_length && content_length > 0) {
            struct timeval body_tv;
            body_tv.tv_sec = body_read_timeout_sec;
            body_tv.tv_usec = 0;
            (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &body_tv, sizeof(body_tv));
            size_t received = 0u;
            bool write_ok = true;
            if (!stream_to_disk && !strbuf_reserve(&body_buf, content_length)) {
                strbuf_free(&body_buf);
                break;
            }
            size_t avail_in_io = io_buf.len - body_offset;
            size_t take_from_io = avail_in_io < content_length ? avail_in_io : content_length;
            if (take_from_io > 0) {
                if (stream_to_disk) {
                    write_ok = write_all_http_fd(body_tmp_fd, io_buf.data + body_offset, take_from_io);
                } else {
                    write_ok = strbuf_append(&body_buf, io_buf.data + body_offset, take_from_io);
                }
                received += take_from_io;
                next_req_offset = body_offset + take_from_io;
            }
            while (write_ok && received < content_length) {
                if (atomic_load_explicit(&srv->stop_flag, memory_order_acquire) != 0 ||
                    hub_stopping(srv->hub)) {
                    write_ok = false;
                    break;
                }
                uint8_t tmp[16384];
                size_t want = content_length - received;
                if (want > sizeof(tmp)) want = sizeof(tmp);
                ssize_t n = conn_read_some_timeout(fd, ssl, tmp, want, body_read_timeout_ms);
                if (n <= 0) {
                    write_ok = false;
                    break;
                }
                if (stream_to_disk) {
                    write_ok = write_all_http_fd(body_tmp_fd, tmp, (size_t)n);
                } else {
                    write_ok = strbuf_append(&body_buf, tmp, (size_t)n);
                }
                received += (size_t)n;
            }
            if (body_tmp_fd >= 0) {
                if (close(body_tmp_fd) != 0) write_ok = false;
                body_tmp_fd = -1;
            }
            if (!write_ok || received < content_length) {
                if (req.body_file_path[0] != '\0') {
                    unlink(req.body_file_path);
                    req.body_file_path[0] = '\0';
                }
                strbuf_free(&body_buf);
                break;
            }
            req.body = stream_to_disk ? NULL : (const uint8_t *)body_buf.data;
            req.body_len = stream_to_disk ? received : body_buf.len;
        }

        /* Restore 10s socket timeout for next keep-alive request */
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        HttpResponse resp;
        resp_init(&resp);

        if (api_route) {
            if (strcmp(req.path, "/auth") == 0) {
                resp.status = 204;
            } else if (strcmp(req.path, "/pairing") == 0) {
                handle_pairing_get(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/pair/code") == 0) {
                handle_pair_code_post(srv->hub, &resp);
            } else if (strcmp(req.path, "/api/pair/exchange") == 0) {
                handle_pair_exchange_post(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/relay/restart") == 0) {
                handle_relay_restart_post(&resp);
            } else if (strcmp(req.path, "/usage") == 0) {
                UsageManager *um = hub_usage(srv->hub);
                if (um) {
                    usage_handle_http(um, &req, &resp);
                } else {
                    resp_set_plain(&resp, 503, "Usage Unavailable");
                }
            } else if (strcmp(req.path, "/image") == 0) {
                handle_image_get(&req, &resp);
            } else if (strcmp(req.path, "/audio") == 0) {
                handle_audio_get(&req, &resp);
            } else if (strcmp(req.path, "/file") == 0) {
                handle_file_get(&req, &resp);
            } else if (strcmp(req.path, "/upload") == 0) {
                handle_upload_post(&req, &resp);
            } else if (strcmp(req.path, "/transcribe") == 0) {
                SpeechManager *sp = hub_speech(srv->hub);
                if (sp) {
                    speech_handle_transcribe(sp, &req, &resp);
                } else {
                    resp_set_plain(&resp, 503, "Speech Unavailable");
                }
            } else if (strcmp(req.path, "/speech/install") == 0) {
                SpeechManager *sp = hub_speech(srv->hub);
                if (sp) {
                    speech_handle_install(sp, &req, &resp);
                } else {
                    resp_set_plain(&resp, 503, "Speech Unavailable");
                }
            } else if (strcmp(req.path, "/api/control-panel") == 0) {
                handle_control_panel_get(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/control-panel/settings") == 0) {
                handle_control_panel_settings_post(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/screen/bootstrap") == 0) {
                handle_screen_bootstrap_post(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/screen/session") == 0) {
                handle_screen_session_delete(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/screen/devices/revoke") == 0) {
                handle_screen_revoke_post(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/screen/windows") == 0) {
                handle_screen_windows_get(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/screen/focus") == 0) {
                handle_screen_focus_post(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/clipboard") == 0) {
                handle_clipboard_post(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/voice/task") == 0) {
                handle_voice_task_post(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/voice/stop") == 0) {
                handle_voice_stop_post(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/voice/dictate") == 0) {
                SpeechManager *sp = hub_speech(srv->hub);
                if (sp) {
                    speech_handle_voice_dictate(sp, &req, &resp);
                } else {
                    resp_set_json_error(&resp, 503, "Speech Unavailable", NULL);
                }
            } else if (strcmp(req.path, "/api/gui/status") == 0) {
                handle_gui_status_get(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/gui/displays") == 0) {
                handle_gui_displays_get(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/gui/windows") == 0) {
                handle_gui_windows_get(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/gui/screenshot") == 0) {
                handle_gui_screenshot_get(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/gui/ax") == 0) {
                handle_gui_ax_get(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/gui/ocr") == 0) {
                handle_gui_ocr_get(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/gui/inspect") == 0) {
                handle_gui_inspect_get(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/gui/observe") == 0) {
                handle_gui_observe_post(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/gui/act") == 0) {
                handle_gui_act_post(srv->hub, &req, &resp);
            } else if (strcmp(req.path, "/api/gui/wait") == 0) {
                handle_gui_wait_post(srv->hub, &req, &resp);
            }
        } else {
            /* Embedded WebFS static asset server */
            const uint8_t *asset_bytes = NULL;
            size_t asset_len = 0;
            const char *asset_mime = NULL;
            const char *lookup = (strcmp(req.path, "/") == 0) ? "/index.html" : req.path;
            bool found = webfs_lookup(lookup, &asset_bytes, &asset_len, &asset_mime);
            if (!found && lookup[0] == '/' && lookup[1] != '\0') {
                found = webfs_lookup(lookup + 1, &asset_bytes, &asset_len, &asset_mime);
            }
            if (found && asset_mime) {
                resp.status = 200;
                snprintf(resp.content_type, sizeof(resp.content_type), "%s", asset_mime);
                snprintf(resp.extra_headers, sizeof(resp.extra_headers), "Cache-Control: no-cache\r\n");
                resp.body = (uint8_t *)(uintptr_t)asset_bytes;
                resp.body_len = asset_len;
                resp.owns_body = false;
            } else {
                resp_set_plain(&resp, 404, "404 page not found");
            }
        }

        bool wrote_ok = send_http_response(srv, fd, ssl, &req, &resp, api_route ? cors_hdrs : NULL, keep_alive);
        resp_cleanup(&resp);
        strbuf_free(&body_buf);
        if (req.body_file_path[0] != '\0') {
            unlink(req.body_file_path);
            req.body_file_path[0] = '\0';
        }

        if (!wrote_ok || !keep_alive) {
            break;
        }

        /* Compact io_buf preserving any pipelined next HTTP request */
        size_t leftover = (io_buf.len > next_req_offset) ? (io_buf.len - next_req_offset) : 0;
        if (leftover > 0) {
            memmove(io_buf.data, io_buf.data + next_req_offset, leftover);
        }
        io_buf.len = leftover;
        if (io_buf.data) {
            io_buf.data[leftover] = '\0';
        }
    }

    strbuf_free(&io_buf);

done:
    if (ssl) {
        (void)SSL_shutdown(ssl);
        SSL_free(ssl);
    }

    /* P2 #5: Unregister fd BEFORE close(fd) so shutdown() never races fd reuse,
       then release slot_idx AFTER close(fd) so stop() waits for complete teardown. */
    pthread_mutex_lock(&srv->conn_mu);
    srv->slots[slot_idx].fd = -1;
    pthread_mutex_unlock(&srv->conn_mu);

    close(fd);

    pthread_mutex_lock(&srv->conn_mu);
    release_conn_slot_locked(srv, slot_idx);
    pthread_mutex_unlock(&srv->conn_mu);
    return NULL;
}

static int create_listener_socket(const char *ip, int port) {
    struct in_addr v4;
    struct in6_addr v6;
    bool is_v6 = false;
    bool is_v4 = false;

    if (strcmp(ip, "localhost") == 0) {
        inet_pton(AF_INET, "127.0.0.1", &v4);
        is_v4 = true;
    } else if (inet_pton(AF_INET, ip, &v4) == 1) {
        is_v4 = true;
    } else if (inet_pton(AF_INET6, ip, &v6) == 1) {
        is_v6 = true;
    } else {
        return -1;
    }

    int fd = socket(is_v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }

    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

    int brc = -1;
    if (is_v4) {
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)port);
        sa.sin_addr = v4;
        brc = bind(fd, (struct sockaddr *)&sa, sizeof(sa));
    } else {
        (void)setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
        struct sockaddr_in6 sa6;
        memset(&sa6, 0, sizeof(sa6));
        sa6.sin6_family = AF_INET6;
        sa6.sin6_port = htons((uint16_t)port);
        sa6.sin6_addr = v6;
        brc = bind(fd, (struct sockaddr *)&sa6, sizeof(sa6));
    }

    if (brc != 0 || listen(fd, 128) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

static int cmp_ip_64(const void *a, const void *b) {
    return strcmp((const char *)a, (const char *)b);
}

static bool fail_log_should_print(HttpServer *srv, const char *ip, int err) {
    for (size_t i = 0; i < srv->fail_log_count; i++) {
        if (strcmp(srv->fail_logs[i].ip, ip) == 0) {
            if (srv->fail_logs[i].last_errno == err) {
                return false;
            }
            srv->fail_logs[i].last_errno = err;
            return true;
        }
    }
    if (srv->fail_log_count < MAX_LISTENERS) {
        snprintf(srv->fail_logs[srv->fail_log_count].ip, 64, "%s", ip);
        srv->fail_logs[srv->fail_log_count].last_errno = err;
        srv->fail_log_count++;
    }
    return true;
}

static void fail_log_clear(HttpServer *srv, const char *ip) {
    for (size_t i = 0; i < srv->fail_log_count; i++) {
        if (strcmp(srv->fail_logs[i].ip, ip) == 0) {
            srv->fail_logs[i] = srv->fail_logs[srv->fail_log_count - 1];
            srv->fail_log_count--;
            return;
        }
    }
}

/* P1 #3 + P2 #11: Reconcile listeners with current interfaces and refresh TLS SANs/cert. */
static void reconcile_listeners(HttpServer *srv) {
    char raw_wanted[MAX_LISTENERS][64];
    size_t raw_count = 0;

    if (srv->auto_bind) {
        raw_count = net_discover_addrs(raw_wanted, MAX_LISTENERS, NULL, 0);
        if (raw_count == 0) {
            snprintf(raw_wanted[0], 64, "127.0.0.1");
            raw_count = 1;
        }
    } else {
        raw_count = srv->fixed_ip_count;
        for (size_t i = 0; i < raw_count; i++) {
            memcpy(raw_wanted[i], srv->fixed_ips[i], 64);
        }
    }

    char wanted[MAX_LISTENERS][64];
    size_t wanted_count = 0;
    for (size_t i = 0; i < raw_count && wanted_count < MAX_LISTENERS; i++) {
        if (raw_wanted[i][0] == '\0') {
            continue;
        }
        bool dup = false;
        for (size_t j = 0; j < wanted_count; j++) {
            if (strcmp(wanted[j], raw_wanted[i]) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            memcpy(wanted[wanted_count], raw_wanted[i], 64);
            wanted_count++;
        }
    }
    if (wanted_count > 1) {
        qsort(wanted, wanted_count, 64, cmp_ip_64);
    }

    char local_host[256] = "";
    bool has_local_host = net_local_hostname(local_host, sizeof(local_host));

    bool wanted_changed = (wanted_count != srv->last_wanted_count);
    if (!wanted_changed) {
        for (size_t i = 0; i < wanted_count; i++) {
            if (strcmp(wanted[i], srv->last_wanted_ips[i]) != 0) {
                wanted_changed = true;
                break;
            }
        }
    }
    uint64_t now_ts_ms = monotonic_ms();
    bool allow_ts_poll = wanted_changed || (srv->next_ts_check_ms == 0u) ||
                         (now_ts_ms >= srv->next_ts_check_ms && hub_is_active(srv->hub));
    if (allow_ts_poll) {
        srv->last_wanted_count = wanted_count;
        for (size_t i = 0; i < wanted_count; i++) {
            memcpy(srv->last_wanted_ips[i], wanted[i], 64);
        }
        if (!net_tailscale_hostname(srv->cached_ts_host, sizeof(srv->cached_ts_host))) {
            srv->cached_ts_host[0] = '\0';
        }
        srv->next_ts_check_ms = monotonic_ms() + 30000u;
    }

    /* Refresh TLS certificate SANs and daily renewal check before binding new listeners */
    if (srv->tls_ctx) {
        const char *san_ptrs[MAX_LISTENERS + 6];
        size_t san_count = 0;
        for (size_t i = 0; i < wanted_count; i++) {
            san_ptrs[san_count++] = wanted[i];
        }
        if (has_local_host) {
            san_ptrs[san_count++] = local_host;
        }
        if (srv->cached_ts_host[0] != '\0') {
            san_ptrs[san_count++] = srv->cached_ts_host;
        }
        san_ptrs[san_count++] = "localhost";
        san_ptrs[san_count++] = "127.0.0.1";
        san_ptrs[san_count++] = "::1";
        if (tls_refresh_sans(srv->tls_ctx, san_ptrs, san_count) != STATUS_OK) {
            fprintf(stderr, "fastcontrol: network certificate refresh failed\n");
            return;
        }
    }

    /* Close listeners whose interface address disappeared */
    size_t keep = 0;
    for (size_t i = 0; i < srv->listener_count; i++) {
        bool still_wanted = false;
        for (size_t j = 0; j < wanted_count; j++) {
            if (strcmp(srv->listeners[i].ip, wanted[j]) == 0) {
                still_wanted = true;
                break;
            }
        }
        if (!still_wanted) {
            if (srv->listeners[i].fd >= 0) {
                close(srv->listeners[i].fd);
            }
            fail_log_clear(srv, srv->listeners[i].ip);
        } else {
            if (keep != i) {
                srv->listeners[keep] = srv->listeners[i];
            }
            keep++;
        }
    }
    srv->listener_count = keep;

    /* Bind newly discovered or previously failed addresses */
    for (size_t i = 0; i < wanted_count && srv->listener_count < MAX_LISTENERS; i++) {
        const char *ip = wanted[i];
        bool already = false;
        for (size_t j = 0; j < srv->listener_count; j++) {
            if (strcmp(srv->listeners[j].ip, ip) == 0) {
                already = true;
                break;
            }
        }
        if (already) {
            continue;
        }
        int lfd = create_listener_socket(ip, srv->port);
        if (lfd < 0) {
            int err = errno;
            if (fail_log_should_print(srv, ip, err)) {
                fprintf(stderr, "fastcontrol: listen %s:%d (will retry): %s\n", ip, srv->port, strerror(err));
            }
            continue;
        }
        fail_log_clear(srv, ip);

        bool is_lo = net_is_loopback_ip(ip);
        bool use_tls = (srv->tls_ctx != NULL && !is_lo);

        Listener *ls = &srv->listeners[srv->listener_count++];
        ls->fd = lfd;
        snprintf(ls->ip, sizeof(ls->ip), "%s", ip);
        ls->use_tls = use_tls;

        const char *scheme = use_tls ? "https" : "http";
        if (strchr(ip, ':') != NULL) {
            fprintf(stderr, "listening on %s://[%s]:%d\n", scheme, ip, srv->port);
        } else {
            fprintf(stderr, "listening on %s://%s:%d\n", scheme, ip, srv->port);
        }
    }

    /* Publish sorted non-loopback URLs (plus .local mDNS hostname) to Hub (preserving tls_pin) */
    char pub_urls[MAX_LISTENERS][256];
    const char *pub_ptrs[MAX_LISTENERS];
    size_t pub_count = 0;
    bool any_tls = false;
    for (size_t i = 0; i < srv->listener_count && pub_count < MAX_LISTENERS; i++) {
        const Listener *ls = &srv->listeners[i];
        if (net_is_loopback_ip(ls->ip)) {
            continue;
        }
        if (ls->use_tls) {
            any_tls = true;
        }
        const char *scheme = ls->use_tls ? "https" : "http";
        if (strchr(ls->ip, ':') != NULL) {
            snprintf(pub_urls[pub_count], 256, "%s://[%s]:%d", scheme, ls->ip, srv->port);
        } else {
            snprintf(pub_urls[pub_count], 256, "%s://%s:%d", scheme, ls->ip, srv->port);
        }
        pub_count++;
    }
    if (pub_count > 0) {
        if (has_local_host && pub_count < MAX_LISTENERS) {
            char cand[256];
            snprintf(cand, sizeof(cand), "%s://%s:%d",
                     any_tls ? "https" : "http", local_host, srv->port);
            bool dup = false;
            for (size_t i = 0; i < pub_count; i++) {
                if (strcmp(pub_urls[i], cand) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                snprintf(pub_urls[pub_count], 256, "%s", cand);
                pub_count++;
            }
        }
        if (srv->cached_ts_host[0] != '\0' && pub_count < MAX_LISTENERS) {
            char cand[256];
            snprintf(cand, sizeof(cand), "%s://%s:%d",
                     any_tls ? "https" : "http", srv->cached_ts_host, srv->port);
            bool dup = false;
            for (size_t i = 0; i < pub_count; i++) {
                if (strcmp(pub_urls[i], cand) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                snprintf(pub_urls[pub_count], 256, "%s", cand);
                pub_count++;
            }
        }
    }
    if (pub_count > 1) {
        qsort(pub_urls, pub_count, 256, net_compare_url_priority);
    }
    for (size_t i = 0; i < pub_count; i++) {
        pub_ptrs[i] = pub_urls[i];
    }
    hub_set_addresses(srv->hub, pub_ptrs, pub_count, NULL);
}

static void send_503_and_close(int cfd, bool use_tls) {
    if (!use_tls) {
        struct timeval tv = {0, 100000};
        (void)setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
        int one = 1;
        (void)setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        const char *resp =
            "HTTP/1.1 503 Service Unavailable\r\n"
            "Content-Type: text/plain; charset=utf-8\r\n"
            "Content-Length: 17\r\n"
            "Connection: close\r\n\r\n"
            "Too Many Clients\n";
        ssize_t ignored = send(cfd, resp, strlen(resp), 0);
        (void)ignored;
    }
    close(cfd);
}

static void *accept_loop_main(void *arg) {
    HttpServer *srv = (HttpServer *)arg;
    uint64_t next_reconcile_ms = monotonic_ms() + RECONCILE_INTERVAL_MS;

    struct pollfd pfds[MAX_LISTENERS + 1];
    while (atomic_load_explicit(&srv->stop_flag, memory_order_acquire) == 0) {
        pthread_mutex_lock(&srv->conn_mu);
        size_t active_conns = srv->active_conns;
        pthread_mutex_unlock(&srv->conn_mu);

        bool active_now = (active_conns > 0u) || hub_is_active(srv->hub);
        uint64_t now = monotonic_ms();
        if ((active_now || srv->listener_count == 0u) && now >= next_reconcile_ms) {
            reconcile_listeners(srv);
            next_reconcile_ms = monotonic_ms() + RECONCILE_INTERVAL_MS;
            now = monotonic_ms();
        }

        size_t nfds = 0;
        pfds[nfds].fd = srv->stop_pipe[0];
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        for (size_t i = 0; i < srv->listener_count; i++) {
            pfds[nfds].fd = srv->listeners[i].fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        /* Strict 0.0% idle dormancy: block indefinitely when dormant with listeners bound. */
        int poll_ms = -1;
        if (active_now || srv->listener_count == 0u) {
            uint64_t rem = (next_reconcile_ms > now) ? (next_reconcile_ms - now) : 0u;
            poll_ms = (rem > RECONCILE_INTERVAL_MS) ? (int)RECONCILE_INTERVAL_MS : (int)rem;
            if (poll_ms < 250) poll_ms = 250;
        }

        int pr = poll(pfds, (nfds_t)nfds, poll_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            continue;
        }
        if (pfds[0].revents & POLLIN) {
            break;
        }

        for (size_t i = 0; i < srv->listener_count; i++) {
            if ((pfds[i + 1].revents & POLLIN) == 0) {
                continue;
            }
            for (;;) {
                struct sockaddr_storage peer;
                memset(&peer, 0, sizeof(peer));
                socklen_t peer_len = sizeof(peer);
                int cfd = accept(srv->listeners[i].fd, (struct sockaddr *)&peer, &peer_len);
                if (cfd < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    if (errno == EMFILE || errno == ENFILE) {
                        /* P2 #4: back off 50 ms on fd exhaustion */
                        struct timespec ts = {0, 50000000L};
                        nanosleep(&ts, NULL);
                    }
                    break;
                }
                (void)fcntl(cfd, F_SETFD, FD_CLOEXEC);
                int cfl = fcntl(cfd, F_GETFL, 0);
                if (cfl >= 0 && (cfl & O_NONBLOCK) != 0) {
                    (void)fcntl(cfd, F_SETFL, cfl & ~O_NONBLOCK);
                }

                char peer_ip[64];
                normalize_peer_ip(&peer, peer_ip);
                if (peer_ip[0] == '\0') {
                    memset(&peer, 0, sizeof(peer));
                    peer_len = sizeof(peer);
                    if (getpeername(cfd, (struct sockaddr *)&peer, &peer_len) == 0) {
                        normalize_peer_ip(&peer, peer_ip);
                    }
                }

                /* Enforce global (128) and per-peer-IP (48) caps atomically BEFORE pthread_create */
                size_t slot_idx = MAX_ACTIVE_HTTP_CONNS;
                bool stopping_now = false;
                bool peer_capped = false;
                pthread_mutex_lock(&srv->conn_mu);
                if (atomic_load_explicit(&srv->stop_flag, memory_order_acquire) != 0) {
                    stopping_now = true;
                } else {
                    slot_idx = claim_conn_slot_locked(srv, cfd, peer_ip, &peer_capped);
                }
                pthread_mutex_unlock(&srv->conn_mu);

                if (stopping_now) {
                    close(cfd);
                    break;
                }
                if (peer_capped || slot_idx >= MAX_ACTIVE_HTTP_CONNS) {
                    send_503_and_close(cfd, srv->listeners[i].use_tls);
                    continue;
                }

                ConnJob *job = (ConnJob *)calloc(1, sizeof(*job));
                if (!job) {
                    pthread_mutex_lock(&srv->conn_mu);
                    release_conn_slot_locked(srv, slot_idx);
                    pthread_mutex_unlock(&srv->conn_mu);
                    close(cfd);
                    continue;
                }
                job->srv = srv;
                job->fd = cfd;
                job->use_tls = srv->listeners[i].use_tls;
                job->slot_idx = slot_idx;

                pthread_attr_t pattr;
                pthread_attr_init(&pattr);
                pthread_attr_setdetachstate(&pattr, PTHREAD_CREATE_DETACHED);
                pthread_t th;
                if (pthread_create(&th, &pattr, conn_worker_main, job) != 0) {
                    free(job);
                    pthread_mutex_lock(&srv->conn_mu);
                    release_conn_slot_locked(srv, slot_idx);
                    pthread_mutex_unlock(&srv->conn_mu);
                    close(cfd);
                }
                pthread_attr_destroy(&pattr);
            }
        }
    }
    return NULL;
}

RelayStatus http_server_start(
    Hub *hub,
    TlsContext *tls_ctx,
    const char *const *bind_ips,
    size_t bind_count,
    int port,
    HttpServer **out_srv
) {
    if (!hub || !out_srv || port <= 0 || port > 65535) {
        return STATUS_ERR_INVALID;
    }
    *out_srv = NULL;
#ifdef SIGPIPE
    (void)signal(SIGPIPE, SIG_IGN);
#endif

    HttpServer *srv = (HttpServer *)calloc(1, sizeof(*srv));
    if (!srv) {
        return STATUS_ERR_NOMEM;
    }
    srv->hub = hub;
    srv->tls_ctx = tls_ctx;
    srv->port = port;
    srv->stop_pipe[0] = -1;
    srv->stop_pipe[1] = -1;
    atomic_init(&srv->stop_flag, 0);
    pthread_mutex_init(&srv->conn_mu, NULL);
    pthread_cond_init(&srv->conn_cv, NULL);
    for (size_t s = 0; s < MAX_ACTIVE_HTTP_CONNS; s++) {
        srv->slots[s].in_use = false;
        srv->slots[s].fd = -1;
        srv->slots[s].peer_ip[0] = '\0';
    }

#ifdef _WIN32
    if (fc_wakeup_pipe(srv->stop_pipe) != 0) {
#else
    if (pipe(srv->stop_pipe) != 0) {
#endif
        pthread_cond_destroy(&srv->conn_cv);
        pthread_mutex_destroy(&srv->conn_mu);
        free(srv);
        return STATUS_ERR_IO;
    }
    for (int i = 0; i < 2; i++) {
        (void)fcntl(srv->stop_pipe[i], F_SETFD, FD_CLOEXEC);
        int fl = fcntl(srv->stop_pipe[i], F_GETFL, 0);
        if (fl >= 0) {
            (void)fcntl(srv->stop_pipe[i], F_SETFL, fl | O_NONBLOCK);
        }
    }

    const RelayConfig *cfg = hub_config(hub);
    if (!bind_ips || bind_count == 0 || (cfg && strcmp(cfg->bind_spec, "auto") == 0)) {
        srv->auto_bind = true;
    } else {
        srv->auto_bind = false;
        for (size_t i = 0; i < bind_count && srv->fixed_ip_count < MAX_LISTENERS; i++) {
            if (bind_ips[i] && bind_ips[i][0] != '\0') {
                snprintf(srv->fixed_ips[srv->fixed_ip_count++], 64, "%s", bind_ips[i]);
            }
        }
    }

    reconcile_listeners(srv);
    if (srv->listener_count == 0) {
        http_server_destroy(srv);
        return STATUS_ERR_IO;
    }

    if (pthread_create(&srv->accept_thread, NULL, accept_loop_main, srv) != 0) {
        http_server_destroy(srv);
        return STATUS_ERR_IO;
    }
    srv->accept_started = true;

    char fp12[13];
    fp12[0] = '\0';
    if (cfg && cfg->token[0] != '\0') {
        unsigned char digest[SHA256_DIGEST_LENGTH];
        SHA256((const unsigned char *)cfg->token, strlen(cfg->token), digest);
        static const char hex[] = "0123456789abcdef";
        for (size_t i = 0u; i < 6u; i++) {
            fp12[i * 2u] = hex[(digest[i] >> 4) & 0x0Fu];
            fp12[i * 2u + 1u] = hex[digest[i] & 0x0Fu];
        }
        fp12[12] = '\0';
    }

    char local_short[160];
    local_short[0] = '\0';
    if (net_local_hostname(local_short, sizeof(local_short))) {
        size_t llen = strlen(local_short);
        if (llen > 6u && strcasecmp(local_short + llen - 6u, ".local") == 0) {
            local_short[llen - 6u] = '\0';
        }
    }

    bool loopback_only = false;
    if (!srv->auto_bind && srv->fixed_ip_count > 0u) {
        loopback_only = true;
        for (size_t i = 0u; i < srv->fixed_ip_count; i++) {
            if (!net_is_loopback_ip(srv->fixed_ips[i])) {
                loopback_only = false;
                break;
            }
        }
    }

    if (!loopback_only) {
        ScreenHost *sh = hub_screen_host(hub);
        SpeechManager *sp = hub_speech(hub);
        bool has_screen = screen_host_available(sh);
        bool has_voice = speech_available(sp) || host_freefall_available();
        uint16_t udp_port = has_screen ? screen_host_udp_port(sh) : 0u;

        net_mdns_start_ex(
            cfg ? cfg->host_name : "fastcontrol",
            port,
            tls_ctx != NULL,
            fp12,
            local_short,
            has_screen,
            has_voice,
            udp_port
        );
    }

    *out_srv = srv;
    return STATUS_OK;
}

void http_server_stop(HttpServer *srv) {
    if (!srv) {
        return;
    }
    net_mdns_stop();

    atomic_store_explicit(&srv->stop_flag, 1, memory_order_release);
    if (srv->stop_pipe[1] >= 0) {
        uint8_t b = 1;
        ssize_t ignored = write(srv->stop_pipe[1], &b, 1);
        (void)ignored;
    }

    if (srv->accept_started) {
        pthread_join(srv->accept_thread, NULL);
        srv->accept_started = false;
    }

    for (size_t i = 0; i < srv->listener_count; i++) {
        if (srv->listeners[i].fd >= 0) {
            close(srv->listeners[i].fd);
            srv->listeners[i].fd = -1;
        }
    }
    srv->listener_count = 0;

    /* Shut down all currently registered client fds and wait for workers to finish */
    pthread_mutex_lock(&srv->conn_mu);
    for (size_t s = 0; s < MAX_ACTIVE_HTTP_CONNS; s++) {
        if (srv->slots[s].in_use && srv->slots[s].fd >= 0) {
            (void)shutdown(srv->slots[s].fd, SHUT_RDWR);
        }
    }
    while (srv->active_conns > 0) {
        pthread_cond_wait(&srv->conn_cv, &srv->conn_mu);
    }
    pthread_mutex_unlock(&srv->conn_mu);
}

void http_server_destroy(HttpServer *srv) {
    if (!srv) {
        return;
    }
    http_server_stop(srv);
    if (srv->stop_pipe[0] >= 0) close(srv->stop_pipe[0]);
    if (srv->stop_pipe[1] >= 0) close(srv->stop_pipe[1]);
    pthread_cond_destroy(&srv->conn_cv);
    pthread_mutex_destroy(&srv->conn_mu);
    free(srv);
}

/* --- Test hooks (unit tests only) --- */

void http_test_normalize_peer_ip(const struct sockaddr_storage *peer, char out_ip[64]);
size_t http_test_active_conns(HttpServer *srv);
bool http_test_slot_cap_matrix(void);

void http_test_normalize_peer_ip(const struct sockaddr_storage *peer, char out_ip[64]) {
    normalize_peer_ip(peer, out_ip);
}

size_t http_test_active_conns(HttpServer *srv) {
    if (!srv) {
        return 0u;
    }
    pthread_mutex_lock(&srv->conn_mu);
    size_t n = srv->active_conns;
    pthread_mutex_unlock(&srv->conn_mu);
    return n;
}

bool http_test_slot_cap_matrix(void) {
    HttpServer *srv = (HttpServer *)calloc(1u, sizeof(*srv));
    if (!srv) {
        return false;
    }
    pthread_mutex_init(&srv->conn_mu, NULL);
    pthread_cond_init(&srv->conn_cv, NULL);
    for (size_t s = 0u; s < MAX_ACTIVE_HTTP_CONNS; s++) {
        srv->slots[s].in_use = false;
        srv->slots[s].fd = -1;
        srv->slots[s].peer_ip[0] = '\0';
    }

    bool ok = true;
    size_t claimed[MAX_ACTIVE_HTTP_CONNS];
    size_t claimed_n = 0u;
    bool capped = false;

    /* Peer 1 fills all 48 per-peer slots */
    for (size_t i = 0u; i < MAX_ACTIVE_CONNS_PER_PEER; i++) {
        size_t idx = claim_conn_slot_locked(srv, (int)(100 + i), "127.0.0.1", &capped);
        if (idx >= MAX_ACTIVE_HTTP_CONNS || capped) {
            ok = false;
            break;
        }
        claimed[claimed_n++] = idx;
    }
    /* 49th from same peer must be rejected with peer_capped = true */
    if (ok) {
        size_t rej = claim_conn_slot_locked(srv, 999, "127.0.0.1", &capped);
        if (rej < MAX_ACTIVE_HTTP_CONNS || !capped || srv->active_conns != MAX_ACTIVE_CONNS_PER_PEER) {
            ok = false;
        }
    }
    /* Peer 2 fills 48 slots (total 96) */
    for (size_t i = 0u; ok && i < MAX_ACTIVE_CONNS_PER_PEER; i++) {
        size_t idx = claim_conn_slot_locked(srv, (int)(200 + i), "192.168.1.50", &capped);
        if (idx >= MAX_ACTIVE_HTTP_CONNS || capped) {
            ok = false;
            break;
        }
        claimed[claimed_n++] = idx;
    }
    if (ok) {
        size_t rej = claim_conn_slot_locked(srv, 998, "192.168.1.50", &capped);
        if (rej < MAX_ACTIVE_HTTP_CONNS || !capped) {
            ok = false;
        }
    }
    /* Peer 3 fills remaining 32 slots to hit 128 global cap */
    size_t rem = MAX_ACTIVE_HTTP_CONNS - claimed_n;
    for (size_t i = 0u; ok && i < rem; i++) {
        size_t idx = claim_conn_slot_locked(srv, (int)(300 + i), "100.67.66.88", &capped);
        if (idx >= MAX_ACTIVE_HTTP_CONNS || capped) {
            ok = false;
            break;
        }
        claimed[claimed_n++] = idx;
    }
    /* 129th from a brand-new 4th peer must hit global cap (peer_capped == false) */
    if (ok) {
        size_t rej = claim_conn_slot_locked(srv, 997, "::1", &capped);
        if (rej < MAX_ACTIVE_HTTP_CONNS || capped || srv->active_conns != MAX_ACTIVE_HTTP_CONNS) {
            ok = false;
        }
    }
    /* Releasing one slot from Peer 1 clears peer_ip/fd/in_use and lets Peer 1 re-claim 1 slot */
    if (ok && claimed_n > 0u) {
        size_t rel = claimed[0];
        release_conn_slot_locked(srv, rel);
        if (srv->slots[rel].in_use || srv->slots[rel].fd != -1 || srv->slots[rel].peer_ip[0] != '\0' ||
            srv->active_conns != MAX_ACTIVE_HTTP_CONNS - 1u) {
            ok = false;
        } else {
            size_t reclaimed = claim_conn_slot_locked(srv, 777, "127.0.0.1", &capped);
            if (reclaimed >= MAX_ACTIVE_HTTP_CONNS || capped || srv->active_conns != MAX_ACTIVE_HTTP_CONNS) {
                ok = false;
            } else {
                claimed[0] = reclaimed;
            }
        }
    }
    /* Releasing every slot returns active_conns to 0 with zero stale fields */
    for (size_t i = 0u; i < claimed_n; i++) {
        release_conn_slot_locked(srv, claimed[i]);
    }
    if (srv->active_conns != 0u) {
        ok = false;
    }
    for (size_t s = 0u; ok && s < MAX_ACTIVE_HTTP_CONNS; s++) {
        if (srv->slots[s].in_use || srv->slots[s].fd != -1 || srv->slots[s].peer_ip[0] != '\0') {
            ok = false;
        }
    }

    pthread_cond_destroy(&srv->conn_cv);
    pthread_mutex_destroy(&srv->conn_mu);
    free(srv);
    return ok;
}
