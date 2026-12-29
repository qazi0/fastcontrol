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
#include <limits.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#ifndef _WIN32
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#define WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
#define WS_HEARTBEAT_MS 20000u
#define WS_PONG_TIMEOUT_MS 15000u
#define WS_CLOSE_TIMEOUT_MS 5000u
#define WS_DEFLATE_MIN_BYTES 256u
#define WS_DEFLATE_REPLY "permessage-deflate; server_no_context_takeover; client_no_context_takeover"

typedef struct WsFrameNode {
    uint8_t *data;
    size_t len;
    size_t sent;
    struct WsFrameNode *next;
} WsFrameNode;

typedef struct WsConn {
    int fd;
    SSL *ssl;
    int wake_pipe[2];
    bool deflate_enabled;
    pthread_mutex_t q_mu;
    WsFrameNode *q_head;
    WsFrameNode *q_tail;
    size_t q_count;
    bool close_requested;
    bool closed;
    bool shutdown_issued;
} WsConn;

bool ws_compute_accept_key(const char *client_key, char out_accept[32]) {
    if (!client_key || !out_accept) {
        return false;
    }
    out_accept[0] = '\0';

    while (*client_key == ' ' || *client_key == '\t') {
        client_key++;
    }
    size_t klen = strlen(client_key);
    while (klen > 0 && (client_key[klen - 1] == ' ' || client_key[klen - 1] == '\t' ||
                        client_key[klen - 1] == '\r' || client_key[klen - 1] == '\n')) {
        klen--;
    }
    if (klen == 0 || klen > 256) {
        return false;
    }

    char concat[320];
    memcpy(concat, client_key, klen);
    memcpy(concat + klen, WS_GUID, sizeof(WS_GUID) - 1);
    size_t total_len = klen + (sizeof(WS_GUID) - 1);

    unsigned char sha1[20];
    unsigned int dlen = 0;
    if (EVP_Digest(concat, total_len, sha1, &dlen, EVP_sha1(), NULL) != 1 || dlen != 20) {
        return false;
    }

    int b64_len = EVP_EncodeBlock((unsigned char *)out_accept, sha1, 20);
    if (b64_len <= 0 || b64_len >= 32) {
        out_accept[0] = '\0';
        return false;
    }
    out_accept[b64_len] = '\0';
    return true;
}

void ws_unmask_payload(uint8_t *buf, size_t len, const uint8_t mask[4]) {
    if (!buf || !mask || len == 0) {
        return;
    }
    for (size_t i = 0; i < len; i++) {
        buf[i] ^= mask[i & 3u];
    }
}

/* --- RFC 7692 permessage-deflate negotiation, compression & decompression --- */

static void ws_trim_ows(const char **p, size_t *len) {
    const char *s = *p;
    size_t n = *len;
    while (n > 0u && (*s == ' ' || *s == '\t')) {
        s++;
        n--;
    }
    while (n > 0u && (s[n - 1u] == ' ' || s[n - 1u] == '\t')) {
        n--;
    }
    *p = s;
    *len = n;
}

static bool ws_parse_window_bits(const char *val, size_t vlen, int *out_bits) {
    ws_trim_ows(&val, &vlen);
    if (vlen >= 2u && val[0] == '"' && val[vlen - 1u] == '"') {
        val++;
        vlen -= 2u;
    }
    if (vlen == 0u || vlen > 2u) {
        return false;
    }
    if (vlen == 2u && val[0] == '0') {
        return false;
    }
    int bits = 0;
    for (size_t i = 0u; i < vlen; i++) {
        if (val[i] < '0' || val[i] > '9') {
            return false;
        }
        bits = bits * 10 + (int)(val[i] - '0');
    }
    if (bits < 8 || bits > 15) {
        return false;
    }
    *out_bits = bits;
    return true;
}

static bool ws_offer_accepts_deflate(const char *offer, size_t offer_len) {
    ws_trim_ows(&offer, &offer_len);
    if (offer_len == 0u) {
        return false;
    }

    /* Extract extension token before first ';' */
    const char *end = offer + offer_len;
    const char *semi = (const char *)memchr(offer, ';', offer_len);
    const char *name = offer;
    size_t name_len = semi ? (size_t)(semi - offer) : offer_len;
    ws_trim_ows(&name, &name_len);

    if (name_len != 18u || memcmp(name, "permessage-deflate", 18u) != 0) {
        return false;
    }
    if (!semi) {
        return true;
    }

    bool seen_server_nct = false;
    bool seen_client_nct = false;
    bool seen_server_mwb = false;
    bool seen_client_mwb = false;

    const char *cur = semi + 1;
    while (cur <= end) {
        /* Scan to next ';' outside quotes */
        bool in_quotes = false;
        const char *seg_end = cur;
        while (seg_end < end) {
            if (*seg_end == '"' && (seg_end == cur || seg_end[-1] != '\\')) {
                in_quotes = !in_quotes;
            } else if (*seg_end == ';' && !in_quotes) {
                break;
            }
            seg_end++;
        }
        if (in_quotes) {
            return false;
        }

        const char *param = cur;
        size_t param_len = (size_t)(seg_end - cur);
        ws_trim_ows(&param, &param_len);
        if (param_len == 0u) {
            return false;
        }

        const char *eq = (const char *)memchr(param, '=', param_len);
        const char *pname = param;
        size_t pname_len = eq ? (size_t)(eq - param) : param_len;
        ws_trim_ows(&pname, &pname_len);

        const char *pval = eq ? (eq + 1) : NULL;
        size_t pval_len = eq ? (size_t)((param + param_len) - (eq + 1)) : 0u;
        if (eq) {
            ws_trim_ows(&pval, &pval_len);
            if (pval_len == 0u) {
                return false;
            }
        }

        if (pname_len == 26u && memcmp(pname, "server_no_context_takeover", 26u) == 0) {
            if (seen_server_nct || eq != NULL) {
                return false;
            }
            seen_server_nct = true;
        } else if (pname_len == 26u && memcmp(pname, "client_no_context_takeover", 26u) == 0) {
            if (seen_client_nct || eq != NULL) {
                return false;
            }
            seen_client_nct = true;
        } else if (pname_len == 22u && memcmp(pname, "server_max_window_bits", 22u) == 0) {
            int bits = 0;
            if (seen_server_mwb || !eq || !ws_parse_window_bits(pval, pval_len, &bits)) {
                return false;
            }
            /* Server compresses with -MAX_WBITS (15); decline offers demanding < 15 bits. */
            if (bits < MAX_WBITS) {
                return false;
            }
            seen_server_mwb = true;
        } else if (pname_len == 22u && memcmp(pname, "client_max_window_bits", 22u) == 0) {
            if (seen_client_mwb) {
                return false;
            }
            if (eq != NULL) {
                int bits = 0;
                if (!ws_parse_window_bits(pval, pval_len, &bits)) {
                    return false;
                }
            }
            seen_client_mwb = true;
        } else {
            return false;
        }

        if (seg_end == end) {
            break;
        }
        cur = seg_end + 1;
    }
    return true;
}

bool ws_negotiate_deflate(const char *sec_ws_extensions, char *out_header, size_t out_cap) {
    if (out_header && out_cap > 0u) {
        out_header[0] = '\0';
    }
    if (!sec_ws_extensions || sec_ws_extensions[0] == '\0') {
        return false;
    }

    const char *cur = sec_ws_extensions;
    while (*cur != '\0') {
        bool in_quotes = false;
        const char *seg_end = cur;
        while (*seg_end != '\0') {
            if (*seg_end == '"' && (seg_end == cur || seg_end[-1] != '\\')) {
                in_quotes = !in_quotes;
            } else if (*seg_end == ',' && !in_quotes) {
                break;
            }
            seg_end++;
        }
        if (!in_quotes && ws_offer_accepts_deflate(cur, (size_t)(seg_end - cur))) {
            if (out_header && out_cap > 0u) {
                (void)snprintf(out_header, out_cap, "%s", WS_DEFLATE_REPLY);
            }
            return true;
        }
        if (*seg_end == '\0') {
            break;
        }
        cur = seg_end + 1;
    }
    return false;
}

bool ws_deflate_compress(
    const uint8_t *in,
    size_t in_len,
    uint8_t **out,
    size_t *out_len
) {
    if (!out || !out_len || (!in && in_len > 0u)) {
        return false;
    }
    *out = NULL;
    *out_len = 0u;
    if (in_len > (size_t)UINT_MAX) {
        return false;
    }

    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit2(&zs, Z_BEST_SPEED, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return false;
    }

    uLong bound = deflateBound(&zs, (uLong)in_len);
    size_t cap = (size_t)bound + 64u;
    if (cap < 64u) {
        (void)deflateEnd(&zs);
        return false;
    }
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) {
        (void)deflateEnd(&zs);
        return false;
    }

    static const uint8_t empty_byte = 0u;
    zs.next_in = (Bytef *)(uintptr_t)(in ? in : &empty_byte);
    zs.avail_in = (uInt)in_len;

    size_t used = 0u;
    bool ok = false;
    for (;;) {
        if (used == cap) {
            if (cap > SIZE_MAX / 2u) {
                break;
            }
            size_t next_cap = cap * 2u;
            uint8_t *grown = (uint8_t *)realloc(buf, next_cap);
            if (!grown) {
                break;
            }
            buf = grown;
            cap = next_cap;
        }
        size_t avail = cap - used;
        uInt out_chunk = (avail > (size_t)UINT_MAX) ? UINT_MAX : (uInt)avail;
        zs.next_out = buf + used;
        zs.avail_out = out_chunk;

        int zret = deflate(&zs, Z_SYNC_FLUSH);
        used += (size_t)(out_chunk - zs.avail_out);
        if (zret == Z_OK) {
            if (zs.avail_in == 0u && zs.avail_out > 0u) {
                ok = true;
                break;
            }
            continue;
        }
        if (zret == Z_BUF_ERROR && zs.avail_in == 0u && zs.avail_out > 0u) {
            ok = true;
            break;
        }
        break;
    }

    (void)deflateEnd(&zs);

    /* RFC 7692 Section 7.2.1: strip trailing 0x00 0x00 0xff 0xff marker. */
    if (!ok || used < 4u ||
        buf[used - 4u] != 0x00u || buf[used - 3u] != 0x00u ||
        buf[used - 2u] != 0xffu || buf[used - 1u] != 0xffu) {
        free(buf);
        return false;
    }

    *out = buf;
    *out_len = used - 4u;
    return true;
}

/* Returns 0 on success, 1009 if uncompressed output exceeds max_out_bytes,
   1007 on malformed deflate stream, or -1 on allocation/internal error. */
int ws_deflate_decompress(
    const uint8_t *in,
    size_t in_len,
    size_t max_out_bytes,
    uint8_t **out,
    size_t *out_len
) {
    if (!out || !out_len) {
        return -1;
    }
    *out = NULL;
    *out_len = 0u;
    if (!in || in_len == 0u) {
        return 1007;
    }
    if (in_len > (size_t)UINT_MAX) {
        return 1009;
    }
    if (max_out_bytes > SIZE_MAX - 2u) {
        max_out_bytes = SIZE_MAX - 2u;
    }

    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
        return -1;
    }

    /* RFC 7692 Section 7.2.2: append 0x00 0x00 0xff 0xff to compressed stream. */
    static const uint8_t tail[4] = { 0x00u, 0x00u, 0xffu, 0xffu };
    size_t cap = (in_len < 512u) ? 1024u : (in_len * 2u);
    if (cap < in_len || cap > max_out_bytes + 1u) {
        cap = max_out_bytes + 1u;
    }
    uint8_t *buf = (uint8_t *)malloc(cap + 1u);
    if (!buf) {
        (void)inflateEnd(&zs);
        return -1;
    }

    size_t used = 0u;
    int phase = 0; /* 0 = feeding in, 1 = feeding tail */
    zs.next_in = (Bytef *)(uintptr_t)in;
    zs.avail_in = (uInt)in_len;

    int status = 0;
    for (;;) {
        if (zs.avail_in == 0u && phase == 0) {
            phase = 1;
            zs.next_in = (Bytef *)(uintptr_t)tail;
            zs.avail_in = 4u;
        }

        if (used == cap) {
            if (used > max_out_bytes) {
                status = 1009;
                break;
            }
            size_t next_cap = cap * 2u;
            if (next_cap < cap || next_cap > max_out_bytes + 1u) {
                next_cap = max_out_bytes + 1u;
            }
            uint8_t *grown = (uint8_t *)realloc(buf, next_cap + 1u);
            if (!grown) {
                status = -1;
                break;
            }
            buf = grown;
            cap = next_cap;
        }

        size_t avail = cap - used;
        uInt out_chunk = (avail > (size_t)UINT_MAX) ? UINT_MAX : (uInt)avail;
        zs.next_out = buf + used;
        zs.avail_out = out_chunk;

        int zret = inflate(&zs, Z_SYNC_FLUSH);
        used += (size_t)(out_chunk - zs.avail_out);

        if (used > max_out_bytes) {
            status = 1009;
            break;
        }
        if (zret == Z_STREAM_END) {
            status = 0;
            break;
        }
        if (zret == Z_BUF_ERROR) {
            if (phase == 1 && zs.avail_in == 0u) {
                status = 0;
                break;
            }
            if (used < cap && phase == 1 && zs.avail_in > 0u) {
                status = 1007;
                break;
            }
            continue;
        }
        if (zret != Z_OK) {
            status = (zret == Z_MEM_ERROR) ? -1 : 1007;
            break;
        }
        if (phase == 1 && zs.avail_in == 0u && zs.avail_out > 0u) {
            status = 0;
            break;
        }
    }

    (void)inflateEnd(&zs);
    if (status != 0) {
        free(buf);
        return status;
    }
    buf[used] = '\0';
    *out = buf;
    *out_len = used;
    return 0;
}

static uint8_t *ws_build_frame(
    uint8_t opcode,
    bool rsv1,
    const uint8_t *payload,
    size_t payload_len,
    size_t *out_len
) {
    size_t hdr_len = 2;
    if (payload_len >= 126 && payload_len <= 65535u) {
        hdr_len = 4;
    } else if (payload_len > 65535u) {
        hdr_len = 10;
    }
    uint8_t *frame = (uint8_t *)malloc(hdr_len + payload_len);
    if (!frame) {
        return NULL;
    }
    frame[0] = (uint8_t)(0x80u | (rsv1 ? 0x40u : 0x00u) | (opcode & 0x0Fu));
    if (payload_len < 126) {
        frame[1] = (uint8_t)payload_len;
    } else if (payload_len <= 65535u) {
        frame[1] = 126u;
        frame[2] = (uint8_t)((payload_len >> 8) & 0xFFu);
        frame[3] = (uint8_t)(payload_len & 0xFFu);
    } else {
        frame[1] = 127u;
        uint64_t plen = (uint64_t)payload_len;
        for (int i = 0; i < 8; i++) {
            frame[2 + i] = (uint8_t)((plen >> (56 - i * 8)) & 0xFFu);
        }
    }
    if (payload_len > 0 && payload) {
        memcpy(frame + hdr_len, payload, payload_len);
    }
    *out_len = hdr_len + payload_len;
    return frame;
}

static void ws_wake_locked(WsConn *conn) {
    if (conn->wake_pipe[1] >= 0) {
        uint8_t byte = 1;
        ssize_t ignored = write(conn->wake_pipe[1], &byte, 1);
        (void)ignored;
    }
}

static bool ws_enqueue_frame(
    WsConn *conn,
    uint8_t opcode,
    bool rsv1,
    const uint8_t *payload,
    size_t payload_len
) {
    size_t frame_len = 0;
    uint8_t *frame = ws_build_frame(opcode, rsv1, payload, payload_len, &frame_len);
    if (!frame) {
        return false;
    }
    WsFrameNode *node = (WsFrameNode *)calloc(1, sizeof(*node));
    if (!node) {
        free(frame);
        return false;
    }
    node->data = frame;
    node->len = frame_len;

    pthread_mutex_lock(&conn->q_mu);
    if (conn->closed || conn->close_requested) {
        pthread_mutex_unlock(&conn->q_mu);
        free(frame);
        free(node);
        return false;
    }
    if (conn->q_count >= MAX_CLIENT_QUEUE) {
        /* Backpressure cap: mark connection to close rather than unbounded growth */
        conn->close_requested = true;
        ws_wake_locked(conn);
        pthread_mutex_unlock(&conn->q_mu);
        free(frame);
        free(node);
        return false;
    }
    if (conn->q_tail) {
        conn->q_tail->next = node;
    } else {
        conn->q_head = node;
    }
    conn->q_tail = node;
    conn->q_count++;
    ws_wake_locked(conn);
    pthread_mutex_unlock(&conn->q_mu);
    return true;
}

static bool ws_enqueue_control_front(WsConn *conn, uint8_t opcode, const uint8_t *payload, size_t payload_len) {
    size_t frame_len = 0;
    uint8_t *frame = ws_build_frame(opcode, false, payload, payload_len, &frame_len);
    if (!frame) {
        return false;
    }
    WsFrameNode *node = (WsFrameNode *)calloc(1, sizeof(*node));
    if (!node) {
        free(frame);
        return false;
    }
    node->data = frame;
    node->len = frame_len;

    pthread_mutex_lock(&conn->q_mu);
    if (conn->closed || conn->close_requested) {
        pthread_mutex_unlock(&conn->q_mu);
        free(frame);
        free(node);
        return false;
    }
    if (conn->q_count >= MAX_CLIENT_QUEUE + 16u) {
        conn->close_requested = true;
        ws_wake_locked(conn);
        pthread_mutex_unlock(&conn->q_mu);
        free(frame);
        free(node);
        return false;
    }
    /* Prioritize Ping (0x09) / Pong (0x0A) ahead of queued data frames so
       heartbeats never starve behind large outgoing snapshots. */
    if (conn->q_head && conn->q_head->sent > 0) {
        node->next = conn->q_head->next;
        conn->q_head->next = node;
        if (!node->next) {
            conn->q_tail = node;
        }
    } else {
        node->next = conn->q_head;
        conn->q_head = node;
        if (!conn->q_tail) {
            conn->q_tail = node;
        }
    }
    conn->q_count++;
    ws_wake_locked(conn);
    pthread_mutex_unlock(&conn->q_mu);
    return true;
}

static void ws_send_cb(void *ws_ctx, const char *json_utf8, size_t len) {
    WsConn *conn = (WsConn *)ws_ctx;
    if (!conn || (!json_utf8 && len > 0)) {
        return;
    }
    bool use_rsv1 = false;
    uint8_t *compressed = NULL;
    const uint8_t *send_ptr = (const uint8_t *)json_utf8;
    size_t send_len = len;
    if (conn->deflate_enabled && len >= WS_DEFLATE_MIN_BYTES) {
        size_t comp_len = 0u;
        if (ws_deflate_compress((const uint8_t *)json_utf8, len, &compressed, &comp_len) &&
            comp_len < len) {
            send_ptr = compressed;
            send_len = comp_len;
            use_rsv1 = true;
        }
    }
    (void)ws_enqueue_frame(conn, 0x01u, use_rsv1, send_ptr, send_len);
    free(compressed);
}

static void ws_close_cb(void *ws_ctx) {
    WsConn *conn = (WsConn *)ws_ctx;
    if (!conn) {
        return;
    }
    pthread_mutex_lock(&conn->q_mu);
    conn->close_requested = true;
    ws_wake_locked(conn);
    if (!conn->shutdown_issued && !conn->closed && conn->fd >= 0) {
        conn->shutdown_issued = true;
        (void)shutdown(conn->fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&conn->q_mu);
}

static bool write_all_blocking(int fd, SSL *ssl, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        if (ssl) {
            int n = SSL_write(ssl, p + sent, (int)(len - sent));
            if (n <= 0) {
                int err = SSL_get_error(ssl, n);
                if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                    struct pollfd pfd;
                    pfd.fd = fd;
                    pfd.events = (err == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
                    pfd.revents = 0;
                    if (poll(&pfd, 1, 5000) <= 0) {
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

typedef enum WsIoResult {
    WS_IO_OK = 0,
    WS_IO_WANT_READ = 1,
    WS_IO_WANT_WRITE = 2,
    WS_IO_CLOSED = 3
} WsIoResult;

static WsIoResult ws_try_write_nonblock(int fd, SSL *ssl, const uint8_t *buf, size_t len, size_t *out_written) {
    *out_written = 0;
    if (len == 0) {
        return WS_IO_OK;
    }
    if (ssl) {
        int chunk = (len > 65536u) ? 65536 : (int)len;
        int n = SSL_write(ssl, buf, chunk);
        if (n > 0) {
            *out_written = (size_t)n;
            return WS_IO_OK;
        }
        int err = SSL_get_error(ssl, n);
        if (err == SSL_ERROR_WANT_READ) return WS_IO_WANT_READ;
        if (err == SSL_ERROR_WANT_WRITE) return WS_IO_WANT_WRITE;
        return WS_IO_CLOSED;
    }
    ssize_t n = send(fd, buf, len, 0);
    if (n > 0) {
        *out_written = (size_t)n;
        return WS_IO_OK;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return WS_IO_WANT_WRITE;
    }
    return WS_IO_CLOSED;
}

static WsIoResult ws_try_read_nonblock(int fd, SSL *ssl, uint8_t *buf, size_t cap, size_t *out_read) {
    *out_read = 0;
    if (ssl) {
        int n = SSL_read(ssl, buf, (int)cap);
        if (n > 0) {
            *out_read = (size_t)n;
            return WS_IO_OK;
        }
        int err = SSL_get_error(ssl, n);
        if (err == SSL_ERROR_WANT_READ) return WS_IO_WANT_READ;
        if (err == SSL_ERROR_WANT_WRITE) return WS_IO_WANT_WRITE;
        return WS_IO_CLOSED;
    }
    ssize_t n = recv(fd, buf, cap, 0);
    if (n > 0) {
        *out_read = (size_t)n;
        return WS_IO_OK;
    }
    if (n == 0) {
        return WS_IO_CLOSED;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return WS_IO_WANT_READ;
    }
    return WS_IO_CLOSED;
}

static void ws_send_close_frame(WsConn *conn, uint16_t code) {
    uint8_t payload[2];
    payload[0] = (uint8_t)((code >> 8) & 0xFFu);
    payload[1] = (uint8_t)(code & 0xFFu);
    (void)ws_enqueue_frame(conn, 0x08u, false, payload, 2);
}

static void ws_free_queue(WsConn *conn) {
    WsFrameNode *cur = conn->q_head;
    conn->q_head = NULL;
    conn->q_tail = NULL;
    conn->q_count = 0;
    while (cur) {
        WsFrameNode *next = cur->next;
        free(cur->data);
        free(cur);
        cur = next;
    }
}

static bool ws_has_actionable_frame(const uint8_t *p, size_t len, bool deflate_enabled) {
    if (!p || len < 2) {
        return false;
    }
    uint8_t b0 = p[0];
    uint8_t b1 = p[1];
    uint8_t forbidden_rsv = deflate_enabled ? 0x30u : 0x70u;
    if ((b0 & forbidden_rsv) != 0 || (b1 & 0x80u) == 0) {
        return true; /* protocol error: process immediately */
    }
    uint8_t flen = (uint8_t)(b1 & 0x7Fu);
    if (flen < 126u) {
        return len >= 6u + (size_t)flen;
    }
    if (flen == 126u) {
        if (len < 4) {
            return false;
        }
        size_t ext = ((size_t)p[2] << 8) | (size_t)p[3];
        return len >= 8u + ext;
    }
    if (len < 10) {
        return false;
    }
    if ((p[2] & 0x80u) != 0) {
        return true; /* invalid 64-bit length MSB */
    }
    uint64_t ext64 = 0;
    for (int i = 0; i < 8; i++) {
        ext64 = (ext64 << 8) | (uint64_t)p[2 + i];
    }
    if (ext64 > MAX_WS_MSG_BYTES) {
        return true; /* oversized frame: send 1009 immediately */
    }
    return len >= 14u + (size_t)ext64;
}

void ws_serve_connection_ex(
    Hub *hub,
    int fd,
    void *ssl_handle,
    const char *sec_ws_key,
    const char *sec_ws_extensions,
    bool events_only,
    const uint8_t *prefetched,
    size_t prefetched_len,
    const atomic_int *server_stop_flag
) {
    if (!hub || fd < 0 || !sec_ws_key) {
        return;
    }

    char accept_key[32];
    if (!ws_compute_accept_key(sec_ws_key, accept_key)) {
        return;
    }

    char ext_reply[128];
    bool deflate_enabled = ws_negotiate_deflate(sec_ws_extensions, ext_reply, sizeof(ext_reply));

    SSL *ssl = (SSL *)ssl_handle;
    char handshake[512];
    int hlen = 0;
    if (deflate_enabled) {
        hlen = snprintf(
            handshake, sizeof(handshake),
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: %s\r\n"
            "Sec-WebSocket-Extensions: %s\r\n"
            "\r\n",
            accept_key,
            ext_reply
        );
    } else {
        hlen = snprintf(
            handshake, sizeof(handshake),
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: %s\r\n"
            "\r\n",
            accept_key
        );
    }
    if (hlen <= 0 || (size_t)hlen >= sizeof(handshake)) {
        return;
    }
    if (!write_all_blocking(fd, ssl, handshake, (size_t)hlen)) {
        return;
    }

    /* Switch socket to non-blocking for full-duplex multiplexed poll() loop */
    int fd_flags = fcntl(fd, F_GETFL, 0);
    if (fd_flags >= 0) {
        (void)fcntl(fd, F_SETFL, fd_flags | O_NONBLOCK);
    }

    WsConn *conn = (WsConn *)calloc(1, sizeof(*conn));
    if (!conn) {
        return;
    }
    conn->fd = fd;
    conn->ssl = ssl;
    conn->deflate_enabled = deflate_enabled;
    conn->wake_pipe[0] = -1;
    conn->wake_pipe[1] = -1;
    pthread_mutex_init(&conn->q_mu, NULL);

#ifdef _WIN32
    if (fc_wakeup_pipe(conn->wake_pipe) != 0) {
#else
    if (pipe(conn->wake_pipe) != 0) {
#endif
        pthread_mutex_destroy(&conn->q_mu);
        free(conn);
        return;
    }
    for (int i = 0; i < 2; i++) {
        (void)fcntl(conn->wake_pipe[i], F_SETFD, FD_CLOEXEC);
        int pfl = fcntl(conn->wake_pipe[i], F_GETFL, 0);
        if (pfl >= 0) {
            (void)fcntl(conn->wake_pipe[i], F_SETFL, pfl | O_NONBLOCK);
        }
    }

    Client *client = hub_client_attach(hub, conn, ws_send_cb, ws_close_cb, events_only);
    if (!client) {
        close(conn->wake_pipe[0]);
        close(conn->wake_pipe[1]);
        pthread_mutex_destroy(&conn->q_mu);
        free(conn);
        return;
    }

    StrBuf in_buf;
    StrBuf frag_buf;
    strbuf_init(&in_buf);
    strbuf_init(&frag_buf);
    if (prefetched && prefetched_len > 0) {
        (void)strbuf_append(&in_buf, prefetched, prefetched_len);
    }

    bool in_fragment = false;
    uint8_t frag_opcode = 0;
    bool frag_compressed = false;
    uint64_t last_ping_ms = monotonic_ms();
    uint64_t ping_sent_ms = 0;
    bool awaiting_pong = false;
    bool running = true;
    bool peer_closed = false;
    bool closing = false;
    uint64_t close_deadline_ms = 0;

    WsFrameNode *cur_write = NULL;
    /* Tracks whether a TLS SSL_write is blocked waiting for retry:
       0 = none, 1 = WANT_WRITE, 2 = WANT_READ. Do not call SSL_read while blocked. */
    int tls_write_blocked = 0;

    while (running) {
        if (server_stop_flag && atomic_load_explicit(server_stop_flag, memory_order_acquire) != 0) {
            break;
        }
        if (hub_stopping(hub)) {
            break;
        }

        /* Drain wake pipe */
        uint8_t drain[64];
        while (read(conn->wake_pipe[0], drain, sizeof(drain)) > 0) {
        }

        /* Check hub close request */
        bool close_req = false;
        pthread_mutex_lock(&conn->q_mu);
        close_req = conn->close_requested;
        if (!cur_write && conn->q_head) {
            cur_write = conn->q_head;
            conn->q_head = cur_write->next;
            if (!conn->q_head) {
                conn->q_tail = NULL;
            }
            cur_write->next = NULL;
            conn->q_count--;
        }
        pthread_mutex_unlock(&conn->q_mu);

        if (close_req && !closing) {
            closing = true;
            peer_closed = true;
            close_deadline_ms = monotonic_ms() + WS_CLOSE_TIMEOUT_MS;
        }

        if (closing) {
            if (!cur_write || monotonic_ms() >= close_deadline_ms) {
                break;
            }
        }

        /* Parse any buffered incoming RFC 6455 frames while not closing */
        size_t consumed = 0;
        while (running && !closing && in_buf.data != NULL && in_buf.len - consumed >= 2) {
            const uint8_t *p = (const uint8_t *)in_buf.data + consumed;
            size_t avail = in_buf.len - consumed;

            uint8_t b0 = p[0];
            uint8_t b1 = p[1];
            bool fin = (b0 & 0x80u) != 0;
            bool rsv1 = (b0 & 0x40u) != 0;
            uint8_t rsv23 = (uint8_t)(b0 & 0x30u);
            uint8_t opcode = (uint8_t)(b0 & 0x0Fu);
            bool masked = (b1 & 0x80u) != 0;
            uint64_t payload_len = (uint64_t)(b1 & 0x7Fu);

            if (rsv23 != 0 || (rsv1 && !deflate_enabled) || !masked) {
                ws_send_close_frame(conn, 1002u);
                peer_closed = true;
                break;
            }

            size_t pos = 2;
            if (payload_len == 126u) {
                if (avail < 4) {
                    break;
                }
                payload_len = ((uint64_t)p[2] << 8) | (uint64_t)p[3];
                pos = 4;
            } else if (payload_len == 127u) {
                if (avail < 10) {
                    break;
                }
                if ((p[2] & 0x80u) != 0) {
                    ws_send_close_frame(conn, 1002u);
                    peer_closed = true;
                    break;
                }
                payload_len = 0;
                for (int i = 0; i < 8; i++) {
                    payload_len = (payload_len << 8) | (uint64_t)p[2 + i];
                }
                pos = 10;
            }

            bool is_control = (opcode >= 0x08u);
            if (is_control && (!fin || rsv1 || payload_len > 125u)) {
                ws_send_close_frame(conn, 1002u);
                peer_closed = true;
                break;
            }
            if (payload_len > MAX_WS_MSG_BYTES) {
                ws_send_close_frame(conn, 1009u);
                peer_closed = true;
                break;
            }

            if (avail < pos + 4u + (size_t)payload_len) {
                break;
            }

            uint8_t mask[4];
            memcpy(mask, p + pos, 4);
            pos += 4;

            size_t plen = (size_t)payload_len;
            uint8_t *payload = (uint8_t *)in_buf.data + consumed + pos;
            ws_unmask_payload(payload, plen, mask);
            consumed += pos + plen;

            if (opcode == 0x08u) {
                /* Close frame: echo close and stop */
                uint16_t code = 1000u;
                if (plen >= 2) {
                    code = (uint16_t)(((uint16_t)payload[0] << 8) | payload[1]);
                }
                ws_send_close_frame(conn, code);
                peer_closed = true;
                break;
            } else if (opcode == 0x09u) {
                /* Ping -> immediate prioritized Pong with identical payload */
                (void)ws_enqueue_control_front(conn, 0x0Au, payload, plen);
            } else if (opcode == 0x0Au) {
                /* Pong */
                awaiting_pong = false;
            } else if (opcode == 0x01u || opcode == 0x02u) {
                if (in_fragment) {
                    ws_send_close_frame(conn, 1002u);
                    peer_closed = true;
                    break;
                }
                if (fin) {
                    if (rsv1) {
                        uint8_t *decompressed = NULL;
                        size_t dec_len = 0u;
                        int drc = ws_deflate_decompress(
                            payload, plen, MAX_WS_MSG_BYTES, &decompressed, &dec_len
                        );
                        if (drc == 0) {
                            hub_handle_ws_message(hub, client, (const char *)decompressed, dec_len);
                            free(decompressed);
                        } else {
                            uint16_t ccode = (drc == 1009) ? 1009u : ((drc == 1007) ? 1007u : 1011u);
                            ws_send_close_frame(conn, ccode);
                            peer_closed = true;
                            break;
                        }
                    } else {
                        hub_handle_ws_message(hub, client, (const char *)payload, plen);
                    }
                } else {
                    in_fragment = true;
                    frag_opcode = opcode;
                    frag_compressed = rsv1;
                    frag_buf.len = 0;
                    if (!strbuf_append(&frag_buf, payload, plen)) {
                        peer_closed = true;
                        break;
                    }
                }
            } else if (opcode == 0x00u) {
                /* RFC 7692 Section 6: RSV1 MUST NOT be set on continuation frames. */
                if (!in_fragment || rsv1) {
                    ws_send_close_frame(conn, 1002u);
                    peer_closed = true;
                    break;
                }
                if (frag_buf.len + plen > MAX_WS_MSG_BYTES) {
                    ws_send_close_frame(conn, 1009u);
                    peer_closed = true;
                    break;
                }
                if (!strbuf_append(&frag_buf, payload, plen)) {
                    peer_closed = true;
                    break;
                }
                if (fin) {
                    (void)frag_opcode;
                    in_fragment = false;
                    bool was_compressed = frag_compressed;
                    frag_compressed = false;
                    if (was_compressed) {
                        uint8_t *decompressed = NULL;
                        size_t dec_len = 0u;
                        int drc = ws_deflate_decompress(
                            (const uint8_t *)(frag_buf.data ? frag_buf.data : ""),
                            frag_buf.len,
                            MAX_WS_MSG_BYTES,
                            &decompressed,
                            &dec_len
                        );
                        frag_buf.len = 0;
                        if (drc == 0) {
                            hub_handle_ws_message(hub, client, (const char *)decompressed, dec_len);
                            free(decompressed);
                        } else {
                            uint16_t ccode = (drc == 1009) ? 1009u : ((drc == 1007) ? 1007u : 1011u);
                            ws_send_close_frame(conn, ccode);
                            peer_closed = true;
                            break;
                        }
                    } else {
                        hub_handle_ws_message(hub, client, frag_buf.data ? frag_buf.data : "", frag_buf.len);
                        frag_buf.len = 0;
                    }
                }
            } else {
                ws_send_close_frame(conn, 1002u);
                peer_closed = true;
                break;
            }
        }

        if (consumed > 0 && in_buf.data != NULL) {
            size_t rem = in_buf.len - consumed;
            if (rem > 0) {
                memmove(in_buf.data, in_buf.data + consumed, rem);
            }
            in_buf.len = rem;
            in_buf.data[rem] = '\0';
        }

        if (peer_closed && !closing) {
            closing = true;
            close_deadline_ms = monotonic_ms() + WS_CLOSE_TIMEOUT_MS;
        }

        /* Heartbeat ping/pong check (using monotonic monotonic_ms) */
        uint64_t now = monotonic_ms();
        if (!closing) {
            if (awaiting_pong && now >= ping_sent_ms && (now - ping_sent_ms >= WS_PONG_TIMEOUT_MS)) {
                break;
            }
            if (!awaiting_pong && now >= last_ping_ms && (now - last_ping_ms >= WS_HEARTBEAT_MS)) {
                uint8_t ts[8];
                for (int i = 0; i < 8; i++) {
                    ts[i] = (uint8_t)((now >> (56 - i * 8)) & 0xFFu);
                }
                if (ws_enqueue_control_front(conn, 0x09u, ts, sizeof(ts))) {
                    awaiting_pong = true;
                    ping_sent_ms = now;
                    last_ping_ms = now;
                }
            }
        } else if (now >= close_deadline_ms) {
            break;
        }

        /* Flush outgoing frames */
        bool write_wants_read = false;
        bool write_wants_write = false;
        for (;;) {
            if (!cur_write) {
                pthread_mutex_lock(&conn->q_mu);
                if (conn->q_head) {
                    cur_write = conn->q_head;
                    conn->q_head = cur_write->next;
                    if (!conn->q_head) {
                        conn->q_tail = NULL;
                    }
                    cur_write->next = NULL;
                    conn->q_count--;
                }
                pthread_mutex_unlock(&conn->q_mu);
            }
            if (!cur_write) {
                tls_write_blocked = 0;
                break;
            }
            size_t wrote = 0;
            WsIoResult wr = ws_try_write_nonblock(
                fd, ssl, cur_write->data + cur_write->sent, cur_write->len - cur_write->sent, &wrote
            );
            if (wr == WS_IO_OK) {
                tls_write_blocked = 0;
                cur_write->sent += wrote;
                if (cur_write->sent >= cur_write->len) {
                    free(cur_write->data);
                    free(cur_write);
                    cur_write = NULL;
                }
            } else if (wr == WS_IO_WANT_WRITE) {
                write_wants_write = true;
                if (ssl) {
                    tls_write_blocked = 1;
                }
                break;
            } else if (wr == WS_IO_WANT_READ) {
                write_wants_read = true;
                if (ssl) {
                    tls_write_blocked = 2;
                }
                break;
            } else {
                tls_write_blocked = 0;
                running = false;
                break;
            }
        }

        if (!running || (closing && !cur_write)) {
            break;
        }

        /* Read incoming data only while not closing and no TLS write is blocked */
        bool read_wants_write = false;
        if (!closing && tls_write_blocked == 0) {
            uint8_t rbuf[16384];
            for (;;) {
                size_t got = 0;
                WsIoResult rr = ws_try_read_nonblock(fd, ssl, rbuf, sizeof(rbuf), &got);
                if (rr == WS_IO_OK && got > 0) {
                    if (!strbuf_append(&in_buf, rbuf, got)) {
                        running = false;
                        break;
                    }
                    if (in_buf.len > MAX_WS_MSG_BYTES + 65536u) {
                        break;
                    }
                } else if (rr == WS_IO_WANT_READ) {
                    break;
                } else if (rr == WS_IO_WANT_WRITE) {
                    read_wants_write = true;
                    break;
                } else {
                    running = false;
                    break;
                }
            }
        }

        if (!running) {
            break;
        }
        /* If we just read bytes forming an actionable frame or SSL has buffered plaintext, loop immediately */
        if (!closing && in_buf.data && ws_has_actionable_frame((const uint8_t *)in_buf.data, in_buf.len, deflate_enabled)) {
            continue;
        }
        if (!closing && tls_write_blocked == 0 && ssl && SSL_pending(ssl) > 0) {
            continue;
        }

        /* Check if more outgoing frames arrived while we were reading */
        bool has_more_out = (cur_write != NULL);
        if (!has_more_out) {
            pthread_mutex_lock(&conn->q_mu);
            has_more_out = (conn->q_head != NULL) || conn->close_requested;
            pthread_mutex_unlock(&conn->q_mu);
            if (has_more_out) {
                continue;
            }
        }

        /* Once closing, drop POLLIN (unless TLS write explicitly requests POLLIN)
           and enforce the bounded close deadline. When a TLS write is blocked,
           poll only the required socket direction before retrying SSL_write. */
        struct pollfd pfds[2];
        pfds[0].fd = fd;
        if (tls_write_blocked == 1) {
            pfds[0].events = POLLOUT;
        } else if (tls_write_blocked == 2) {
            pfds[0].events = POLLIN;
        } else {
            pfds[0].events = closing ? 0 : POLLIN;
            if (write_wants_write || read_wants_write) {
                pfds[0].events |= POLLOUT;
            }
            if (write_wants_read) {
                pfds[0].events |= POLLIN;
            }
        }
        pfds[0].revents = 0;

        pfds[1].fd = conn->wake_pipe[0];
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;

        int poll_ms = WS_HEARTBEAT_MS;
        uint64_t cur_ms = monotonic_ms();
        if (closing) {
            if (cur_ms >= close_deadline_ms) {
                break;
            }
            uint64_t rem_ms = close_deadline_ms - cur_ms;
            if (rem_ms < (uint64_t)poll_ms) {
                poll_ms = (int)rem_ms;
            }
        } else {
            /* Sleep cleanly until exact next heartbeat ping or pong deadline (0 wasted 4Hz wakes). */
            uint64_t target_ms = awaiting_pong
                ? (ping_sent_ms + WS_PONG_TIMEOUT_MS)
                : (last_ping_ms + WS_HEARTBEAT_MS);
            if (target_ms <= cur_ms) {
                poll_ms = 0;
            } else {
                uint64_t rem_ms = target_ms - cur_ms;
                poll_ms = (rem_ms > 60000u) ? 60000 : (int)rem_ms;
            }
        }

        int pr = poll(pfds, 2, poll_ms);
        if (pr < 0 && errno != EINTR) {
            break;
        }
    }

    if (cur_write) {
        free(cur_write->data);
        free(cur_write);
        cur_write = NULL;
    }

    /* Mark closed before detaching so late hub callbacks become immediate no-ops */
    pthread_mutex_lock(&conn->q_mu);
    conn->closed = true;
    pthread_mutex_unlock(&conn->q_mu);

    hub_client_detach(hub, client);

    strbuf_free(&in_buf);
    strbuf_free(&frag_buf);
    ws_free_queue(conn);
    close(conn->wake_pipe[0]);
    close(conn->wake_pipe[1]);
    pthread_mutex_destroy(&conn->q_mu);
    free(conn);
}

void ws_serve_connection(
    Hub *hub,
    int fd,
    void *ssl_handle,
    const char *sec_ws_key,
    bool events_only,
    const uint8_t *prefetched,
    size_t prefetched_len,
    const atomic_int *server_stop_flag
) {
    ws_serve_connection_ex(
        hub,
        fd,
        ssl_handle,
        sec_ws_key,
        NULL,
        events_only,
        prefetched,
        prefetched_len,
        server_stop_flag
    );
}
