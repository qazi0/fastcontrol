#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include "codex_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifndef _WIN32
#include <poll.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <libproc.h>
#include <sys/proc_info.h>
#endif

#ifndef _WIN32
extern char **environ;
#endif

#define APPSRV_MAX_MSG_BYTES (32u * 1024u * 1024u)
#define APPSRV_HANDSHAKE_TIMEOUT_MS 5000
#define APPSRV_INIT_TIMEOUT_MS 10000

typedef struct RpcPending {
    char id[64];
    pthread_cond_t cond;
    bool done;
    bool closed;
    bool linked;
    yyjson_doc *resp_doc;
    struct RpcPending *next;
} RpcPending;

struct CodexAppServer {
    char daemon_sock_path[512];
    char codex_bin_path[768];
    char home_dir[512];

    AppServerNotifyFn on_notify;
    AppServerRequestFn on_request;
    AppServerResetFn on_reset;
    void *cb_ctx;

    int wake_pipe[2];
    atomic_int mode_atomic;

    pthread_mutex_t write_mu;
    pthread_mutex_t mu;
    pthread_cond_t connect_cv;
    bool connecting;

    AppServerMode mode;
    int ws_fd;
    int stdio_in_fd;
    int stdio_out_fd;
    pid_t stdio_pid;

    StrBuf rx_buf;
    uint64_t seq;
    bool reader_running;
    bool stop_requested;
    bool shutting_down;
    bool notify_reset_on_drop;
    pthread_t reader_thread;

    RpcPending *pending_head;
};

static bool set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD);
    return flags >= 0 && fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

static bool set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static void timespec_add_ms(struct timespec *ts, int64_t ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    if (ms <= 0) {
        return;
    }
    ts->tv_sec += (time_t)(ms / 1000);
    ts->tv_nsec += (long)((ms % 1000) * 1000000LL);
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

static void wake_signal(CodexAppServer *as) {
    if (as->wake_pipe[1] >= 0) {
        uint8_t b = 1;
        ssize_t wr = write(as->wake_pipe[1], &b, 1);
        (void)wr;
    }
}

static void wake_drain(CodexAppServer *as) {
    if (as->wake_pipe[0] >= 0) {
        uint8_t tmp[64];
        while (read(as->wake_pipe[0], tmp, sizeof(tmp)) > 0) {
        }
    }
}

static RelayStatus write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return STATUS_ERR_IO;
        }
        if (n == 0) {
            return STATUS_ERR_IO;
        }
        off += (size_t)n;
    }
    return STATUS_OK;
}

/* ============================================================================
 * RFC 6455 WebSocket Client over Unix Domain Socket (Tier 1)
 * ============================================================================ */

static int dial_unix_socket(const char *path) {
#ifdef _WIN32
    (void)path;
    return -1;
#else
    if (!path || path[0] == '\0') {
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    size_t plen = strlen(path);
    if (plen >= sizeof(addr.sun_path)) {
        return -1;
    }
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, plen + 1);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    (void)set_cloexec(fd);
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
#endif
}

static RelayStatus poll_read_some(CodexAppServer *as, int fd, void *buf, size_t cap,
                               uint64_t deadline_ms, ssize_t *out_n) {
    *out_n = 0;
    for (;;) {
        int timeout_ms = -1;
        if (deadline_ms > 0) {
            uint64_t now = monotonic_ms();
            if (now >= deadline_ms) {
                return STATUS_ERR_TIMEOUT;
            }
            uint64_t rem = deadline_ms - now;
            timeout_ms = (rem > 60000u) ? 60000 : (int)rem;
        }

        struct pollfd pfds[2];
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = as->wake_pipe[0];
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;

        int rc = poll(pfds, 2, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return STATUS_ERR_IO;
        }
        if (rc == 0) {
            return STATUS_ERR_TIMEOUT;
        }
        if (pfds[1].revents & (POLLIN | POLLERR | POLLHUP)) {
            return STATUS_ERR_IO;
        }
        if (pfds[0].revents & (POLLERR | POLLNVAL)) {
            return STATUS_ERR_IO;
        }
        if (pfds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(fd, buf, cap);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN) {
                    continue;
                }
                return STATUS_ERR_IO;
            }
            if (n == 0) {
                return STATUS_ERR_IO;
            }
            *out_n = n;
            return STATUS_OK;
        }
    }
}

static bool ascii_strncaseeq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static RelayStatus ws_client_handshake(CodexAppServer *as, int fd) {
    uint8_t nonce[16];
    if (RAND_bytes(nonce, (int)sizeof(nonce)) != 1) {
#ifdef __APPLE__
        arc4random_buf(nonce, sizeof(nonce));
#else
        return STATUS_ERR_IO;
#endif
    }
    unsigned char key_b64[32];
    int klen = EVP_EncodeBlock(key_b64, nonce, (int)sizeof(nonce));
    if (klen <= 0 || klen >= (int)sizeof(key_b64)) {
        return STATUS_ERR_PROTO;
    }
    key_b64[klen] = '\0';

    char expected_accept[32];
    if (!ws_compute_accept_key((const char *)key_b64, expected_accept)) {
        return STATUS_ERR_PROTO;
    }

    char req[512];
    int rlen = snprintf(
        req, sizeof(req),
        "GET /rpc HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n",
        (const char *)key_b64);
    if (rlen <= 0 || (size_t)rlen >= sizeof(req)) {
        return STATUS_ERR_INVALID;
    }
    if (write_all_fd(fd, (const uint8_t *)req, (size_t)rlen) != STATUS_OK) {
        return STATUS_ERR_IO;
    }

    strbuf_free(&as->rx_buf);
    strbuf_init(&as->rx_buf);
    uint64_t deadline = monotonic_ms() + APPSRV_HANDSHAKE_TIMEOUT_MS;
    const char *hdr_end = NULL;

    while (!hdr_end) {
        if (as->rx_buf.len >= 16384u) {
            return STATUS_ERR_PROTO;
        }
        char tmp[2048];
        ssize_t n = 0;
        RelayStatus st = poll_read_some(as, fd, tmp, sizeof(tmp), deadline, &n);
        if (st != STATUS_OK) {
            return st;
        }
        if (!strbuf_append(&as->rx_buf, tmp, (size_t)n)) {
            return STATUS_ERR_NOMEM;
        }
        hdr_end = (const char *)memmem(as->rx_buf.data, as->rx_buf.len, "\r\n\r\n", 4);
    }

    size_t hdr_len = (size_t)(hdr_end - as->rx_buf.data);
    /* Verify HTTP 101 Switching Protocols */
    if (hdr_len < 12 ||
        (strncmp(as->rx_buf.data, "HTTP/1.1 101", 12) != 0 &&
         strncmp(as->rx_buf.data, "HTTP/1.0 101", 12) != 0)) {
        return STATUS_ERR_PROTO;
    }

    /* Verify Sec-WebSocket-Accept header */
    bool accept_ok = false;
    const char *line = as->rx_buf.data;
    const char *end = as->rx_buf.data + hdr_len;
    while (line < end) {
        const char *crlf = (const char *)memmem(line, (size_t)(end - line), "\r\n", 2);
        size_t llen = crlf ? (size_t)(crlf - line) : (size_t)(end - line);
        const char *colon = (const char *)memchr(line, ':', llen);
        if (colon) {
            size_t ksz = (size_t)(colon - line);
            if (ksz == 20 && ascii_strncaseeq(line, "sec-websocket-accept", 20)) {
                const char *val = colon + 1;
                size_t vlen = llen - ksz - 1;
                while (vlen > 0 && (*val == ' ' || *val == '\t')) {
                    val++;
                    vlen--;
                }
                while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) {
                    vlen--;
                }
                if (vlen == strlen(expected_accept) &&
                    memcmp(val, expected_accept, vlen) == 0) {
                    accept_ok = true;
                }
            }
        }
        if (!crlf) {
            break;
        }
        line = crlf + 2;
    }

    if (!accept_ok) {
        return STATUS_ERR_PROTO;
    }

    /* Keep any bytes received past \r\n\r\n as initial WebSocket frame data */
    size_t body_off = hdr_len + 4;
    size_t rem = as->rx_buf.len - body_off;
    if (rem > 0) {
        memmove(as->rx_buf.data, as->rx_buf.data + body_off, rem);
    }
    as->rx_buf.len = rem;
    if (as->rx_buf.data) {
        as->rx_buf.data[rem] = '\0';
    }
    return STATUS_OK;
}

static RelayStatus ws_write_frame_fd(int fd, uint8_t opcode, const uint8_t *payload, size_t len) {
    uint8_t hdr[14];
    size_t hlen = 0;
    hdr[hlen++] = (uint8_t)(0x80u | (opcode & 0x0fu));
    if (len < 126u) {
        hdr[hlen++] = (uint8_t)(0x80u | len);
    } else if (len <= 65535u) {
        hdr[hlen++] = (uint8_t)(0x80u | 126u);
        hdr[hlen++] = (uint8_t)((len >> 8) & 0xffu);
        hdr[hlen++] = (uint8_t)(len & 0xffu);
    } else {
        hdr[hlen++] = (uint8_t)(0x80u | 127u);
        uint64_t l64 = (uint64_t)len;
        for (int i = 7; i >= 0; i--) {
            hdr[hlen++] = (uint8_t)((l64 >> (i * 8)) & 0xffu);
        }
    }

    uint8_t mask[4];
    if (RAND_bytes(mask, 4) != 1) {
#ifdef __APPLE__
        arc4random_buf(mask, 4);
#else
        mask[0] = 0x5a; mask[1] = 0xa5; mask[2] = 0x3c; mask[3] = 0xc3;
#endif
    }
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;

    RelayStatus st = write_all_fd(fd, hdr, hlen);
    if (st != STATUS_OK || len == 0) {
        return st;
    }

    uint8_t *masked = (uint8_t *)malloc(len);
    if (!masked) {
        return STATUS_ERR_NOMEM;
    }
    memcpy(masked, payload, len);
    ws_unmask_payload(masked, len, mask);
    st = write_all_fd(fd, masked, len);
    free(masked);
    return st;
}

static RelayStatus rx_read_exact(CodexAppServer *as, int fd, uint8_t *dst, size_t need) {
    size_t off = 0;
    if (as->rx_buf.len > 0) {
        size_t take = (as->rx_buf.len < need) ? as->rx_buf.len : need;
        memcpy(dst, as->rx_buf.data, take);
        size_t rem = as->rx_buf.len - take;
        if (rem > 0) {
            memmove(as->rx_buf.data, as->rx_buf.data + take, rem);
        }
        as->rx_buf.len = rem;
        off += take;
    }
    while (off < need) {
        ssize_t n = 0;
        RelayStatus st = poll_read_some(as, fd, dst + off, need - off, 0, &n);
        if (st != STATUS_OK) {
            return st;
        }
        off += (size_t)n;
    }
    return STATUS_OK;
}

static RelayStatus ws_read_message(CodexAppServer *as, int fd, StrBuf *out_msg) {
    strbuf_init(out_msg);
    bool in_frag = false;

    for (;;) {
        uint8_t b[2];
        RelayStatus st = rx_read_exact(as, fd, b, 2);
        if (st != STATUS_OK) {
            strbuf_free(out_msg);
            return st;
        }
        bool fin = (b[0] & 0x80u) != 0;
        uint8_t opcode = (uint8_t)(b[0] & 0x0fu);
        bool masked = (b[1] & 0x80u) != 0;
        uint64_t plen = (uint64_t)(b[1] & 0x7fu);

        if (plen == 126u) {
            uint8_t ext[2];
            st = rx_read_exact(as, fd, ext, 2);
            if (st != STATUS_OK) {
                strbuf_free(out_msg);
                return st;
            }
            plen = ((uint64_t)ext[0] << 8) | (uint64_t)ext[1];
        } else if (plen == 127u) {
            uint8_t ext[8];
            st = rx_read_exact(as, fd, ext, 8);
            if (st != STATUS_OK) {
                strbuf_free(out_msg);
                return st;
            }
            plen = 0;
            for (int i = 0; i < 8; i++) {
                plen = (plen << 8) | (uint64_t)ext[i];
            }
        }

        if (plen > APPSRV_MAX_MSG_BYTES) {
            strbuf_free(out_msg);
            return STATUS_ERR_PROTO;
        }

        uint8_t mask[4] = {0, 0, 0, 0};
        if (masked) {
            st = rx_read_exact(as, fd, mask, 4);
            if (st != STATUS_OK) {
                strbuf_free(out_msg);
                return st;
            }
        }

        uint8_t *payload = NULL;
        if (plen > 0) {
            payload = (uint8_t *)malloc((size_t)plen);
            if (!payload) {
                strbuf_free(out_msg);
                return STATUS_ERR_NOMEM;
            }
            st = rx_read_exact(as, fd, payload, (size_t)plen);
            if (st != STATUS_OK) {
                free(payload);
                strbuf_free(out_msg);
                return st;
            }
            if (masked) {
                ws_unmask_payload(payload, (size_t)plen, mask);
            }
        }

        if (opcode == 0x8u) {
            /* Close frame */
            pthread_mutex_lock(&as->write_mu);
            (void)ws_write_frame_fd(fd, 0x8u, NULL, 0);
            pthread_mutex_unlock(&as->write_mu);
            free(payload);
            strbuf_free(out_msg);
            return STATUS_ERR_IO;
        }
        if (opcode == 0x9u) {
            /* Ping -> reply Pong */
            pthread_mutex_lock(&as->write_mu);
            (void)ws_write_frame_fd(fd, 0xAu, payload, (size_t)plen);
            pthread_mutex_unlock(&as->write_mu);
            free(payload);
            continue;
        }
        if (opcode == 0xAu) {
            /* Pong -> ignore */
            free(payload);
            continue;
        }

        if (opcode == 0x1u || opcode == 0x2u) {
            if (in_frag) {
                free(payload);
                strbuf_free(out_msg);
                return STATUS_ERR_PROTO;
            }
            out_msg->len = 0;
            in_frag = !fin;
        } else if (opcode == 0x0u) {
            if (!in_frag) {
                free(payload);
                strbuf_free(out_msg);
                return STATUS_ERR_PROTO;
            }
            if (fin) {
                in_frag = false;
            }
        } else {
            free(payload);
            strbuf_free(out_msg);
            return STATUS_ERR_PROTO;
        }

        if (plen > 0) {
            if (out_msg->len + (size_t)plen > APPSRV_MAX_MSG_BYTES ||
                !strbuf_append(out_msg, payload, (size_t)plen)) {
                free(payload);
                strbuf_free(out_msg);
                return STATUS_ERR_NOMEM;
            }
        }
        free(payload);

        if (fin) {
            return STATUS_OK;
        }
    }
}

/* ============================================================================
 * Stdio NDJSON Transport (Tier 3)
 * ============================================================================ */

static RelayStatus stdio_read_line(CodexAppServer *as, int fd, StrBuf *out_msg) {
    strbuf_init(out_msg);
    for (;;) {
        if (as->rx_buf.len > 0) {
            char *nl = (char *)memchr(as->rx_buf.data, '\n', as->rx_buf.len);
            if (nl) {
                size_t llen = (size_t)(nl - as->rx_buf.data);
                size_t copy_len = llen;
                if (copy_len > 0 && as->rx_buf.data[copy_len - 1] == '\r') {
                    copy_len--;
                }
                if (copy_len > 0 && !strbuf_append(out_msg, as->rx_buf.data, copy_len)) {
                    strbuf_free(out_msg);
                    return STATUS_ERR_NOMEM;
                }
                size_t rem = as->rx_buf.len - (llen + 1);
                if (rem > 0) {
                    memmove(as->rx_buf.data, nl + 1, rem);
                }
                as->rx_buf.len = rem;
                return STATUS_OK;
            }
            if (as->rx_buf.len > APPSRV_MAX_MSG_BYTES) {
                return STATUS_ERR_PROTO;
            }
        }
        char tmp[8192];
        ssize_t n = 0;
        RelayStatus st = poll_read_some(as, fd, tmp, sizeof(tmp), 0, &n);
        if (st != STATUS_OK) {
            strbuf_free(out_msg);
            return st;
        }
        if (!strbuf_append(&as->rx_buf, tmp, (size_t)n)) {
            strbuf_free(out_msg);
            return STATUS_ERR_NOMEM;
        }
    }
}

static char **build_spawn_env(const char *home_dir, size_t *out_count) {
    size_t count = 0;
    while (environ && environ[count]) {
        count++;
    }
    char **envp = (char **)calloc(count + 2, sizeof(char *));
    if (!envp) {
        *out_count = 0;
        return NULL;
    }
    bool found_path = false;
    size_t out_i = 0;
    for (size_t i = 0; i < count; i++) {
#ifdef _WIN32
        if (strncasecmp(environ[i], "PATH=", 5) == 0) {
            found_path = true;
            StrBuf b;
            strbuf_init(&b);
            strbuf_append_str(&b, environ[i]);
            strbuf_append(&b, ";", 1);
            strbuf_append_str(&b, home_dir);
            strbuf_append_str(&b, "\\.local\\bin;");
            strbuf_append_str(&b, home_dir);
            strbuf_append_str(&b, "\\AppData\\Roaming\\npm");
            envp[out_i++] = b.data;
        } else {
#else
        if (strncmp(environ[i], "PATH=", 5) == 0) {
            found_path = true;
            StrBuf b;
            strbuf_init(&b);
            strbuf_append_str(&b, environ[i]);
            strbuf_append(&b, ":", 1);
            strbuf_append_str(&b, home_dir);
            strbuf_append_str(&b, "/.local/bin:/opt/homebrew/bin:/usr/local/bin");
            envp[out_i++] = b.data;
        } else {
#endif
            size_t len = strlen(environ[i]);
            char *cp = (char *)malloc(len + 1);
            if (cp) {
                memcpy(cp, environ[i], len + 1);
                envp[out_i++] = cp;
            }
        }
    }
    if (!found_path) {
        StrBuf b;
        strbuf_init(&b);
#ifdef _WIN32
        strbuf_append_str(&b, "PATH=");
        strbuf_append_str(&b, home_dir);
        strbuf_append_str(&b, "\\.local\\bin;");
        strbuf_append_str(&b, home_dir);
        strbuf_append_str(&b, "\\AppData\\Roaming\\npm");
#else
        strbuf_append_str(&b, "PATH=/usr/bin:/bin:/usr/sbin:/sbin:");
        strbuf_append_str(&b, home_dir);
        strbuf_append_str(&b, "/.local/bin:/opt/homebrew/bin:/usr/local/bin");
#endif
        envp[out_i++] = b.data;
    }
    envp[out_i] = NULL;
    *out_count = out_i;
    return envp;
}

static void free_spawn_env(char **envp, size_t count) {
    if (!envp) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free(envp[i]);
    }
    free(envp);
}

/* ============================================================================
 * Shared JSON-RPC 2.0 Transport Layer (Tier 1 + Tier 3)
 * ============================================================================ */

static RelayStatus appserver_write_json(CodexAppServer *as, yyjson_mut_doc *doc) {
    size_t len = 0;
    char *json = yyjson_mut_to_str(doc, &len);
    if (!json || len == 0 || len > APPSRV_MAX_MSG_BYTES) {
        free(json);
        return STATUS_ERR_NOMEM;
    }

    pthread_mutex_lock(&as->write_mu);
    pthread_mutex_lock(&as->mu);
    AppServerMode mode = as->mode;
    int ws_fd = as->ws_fd;
    int in_fd = as->stdio_in_fd;
    bool stopping = as->stop_requested;
    pthread_mutex_unlock(&as->mu);

    RelayStatus st = STATUS_ERR_IO;
    if (!stopping) {
        if (mode == APPSRV_DAEMON_WS && ws_fd >= 0) {
            st = ws_write_frame_fd(ws_fd, 0x1u, (const uint8_t *)json, len);
        } else if (mode == APPSRV_STDIO && in_fd >= 0) {
            st = write_all_fd(in_fd, (const uint8_t *)json, len);
            if (st == STATUS_OK) {
                uint8_t nl = '\n';
                st = write_all_fd(in_fd, &nl, 1);
            }
        }
    }
    pthread_mutex_unlock(&as->write_mu);
    free(json);
    return st;
}

static void fail_all_pending_locked(CodexAppServer *as) {
    RpcPending *cur = as->pending_head;
    as->pending_head = NULL;
    while (cur) {
        RpcPending *next = cur->next;
        cur->next = NULL;
        cur->linked = false;
        cur->closed = true;
        pthread_cond_signal(&cur->cond);
        cur = next;
    }
}

static bool deliver_pending(CodexAppServer *as, const char *id_str, yyjson_doc *doc) {
    if (!id_str || id_str[0] == '\0') {
        return false;
    }
    pthread_mutex_lock(&as->mu);
    RpcPending **pp = &as->pending_head;
    RpcPending *found = NULL;
    while (*pp) {
        if (strcmp((*pp)->id, id_str) == 0) {
            found = *pp;
            *pp = found->next;
            found->next = NULL;
            found->linked = false;
            found->resp_doc = doc;
            found->done = true;
            pthread_cond_signal(&found->cond);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&as->mu);
    return found != NULL;
}

static void teardown_transport_fds(CodexAppServer *as, bool fire_reset) {
    pthread_mutex_lock(&as->write_mu);
    pthread_mutex_lock(&as->mu);
    AppServerMode old_mode = as->mode;
    int ws_fd = as->ws_fd;
    int in_fd = as->stdio_in_fd;
    int out_fd = as->stdio_out_fd;
    pid_t pid = as->stdio_pid;
    bool should_notify = fire_reset && as->notify_reset_on_drop && old_mode != APPSRV_NONE;

    as->mode = APPSRV_NONE;
    atomic_store(&as->mode_atomic, (int)APPSRV_NONE);
    as->ws_fd = -1;
    as->stdio_in_fd = -1;
    as->stdio_out_fd = -1;
    as->stdio_pid = 0;
    as->notify_reset_on_drop = false;
    fail_all_pending_locked(as);
    pthread_mutex_unlock(&as->mu);

    if (ws_fd >= 0) {
        close(ws_fd);
    }
    if (in_fd >= 0) {
        close(in_fd);
    }
    if (out_fd >= 0) {
        close(out_fd);
    }
    pthread_mutex_unlock(&as->write_mu);

    if (pid > 0) {
        (void)kill(-pid, SIGTERM);
        uint64_t deadline = monotonic_ms() + 250u;
        int status = 0;
        bool reaped = false;
        while (monotonic_ms() < deadline) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid || w < 0) {
                reaped = true;
                break;
            }
            struct timespec ts = {0, 20000000L};
            (void)nanosleep(&ts, NULL);
        }
        if (!reaped) {
            (void)kill(-pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        }
    }

    if (should_notify && as->on_reset) {
        as->on_reset(as->cb_ctx, old_mode);
    }
}

static void *appserver_reader_main(void *arg) {
    CodexAppServer *as = (CodexAppServer *)arg;

    for (;;) {
        pthread_mutex_lock(&as->mu);
        AppServerMode mode = as->mode;
        int ws_fd = as->ws_fd;
        int out_fd = as->stdio_out_fd;
        bool stop = as->stop_requested;
        pthread_mutex_unlock(&as->mu);

        if (stop || mode == APPSRV_NONE) {
            break;
        }

        StrBuf msg;
        RelayStatus st = STATUS_ERR_IO;
        if (mode == APPSRV_DAEMON_WS && ws_fd >= 0) {
            st = ws_read_message(as, ws_fd, &msg);
        } else if (mode == APPSRV_STDIO && out_fd >= 0) {
            st = stdio_read_line(as, out_fd, &msg);
        }

        if (st != STATUS_OK) {
            break;
        }
        if (!msg.data || msg.len == 0) {
            strbuf_free(&msg);
            continue;
        }

        yyjson_doc *doc = yyjson_read(msg.data, msg.len, 0);
        strbuf_free(&msg);
        if (!doc) {
            continue;
        }
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (!root || !yyjson_is_obj(root)) {
            yyjson_doc_free(doc);
            continue;
        }

        yyjson_val *idv = yyjson_obj_get(root, "id");
        yyjson_val *mv = yyjson_obj_get(root, "method");
        const char *method = (mv && yyjson_is_str(mv)) ? yyjson_get_str(mv) : "";

        if (idv && method[0] == '\0') {
            /* JSON-RPC response to our outgoing call */
            char id_buf[64];
            id_buf[0] = '\0';
            if (yyjson_is_str(idv)) {
                snprintf(id_buf, sizeof(id_buf), "%s", yyjson_get_str(idv));
            } else if (yyjson_is_sint(idv)) {
                snprintf(id_buf, sizeof(id_buf), "%lld", (long long)yyjson_get_sint(idv));
            } else if (yyjson_is_uint(idv)) {
                snprintf(id_buf, sizeof(id_buf), "%llu", (unsigned long long)yyjson_get_uint(idv));
            }
            if (!deliver_pending(as, id_buf, doc)) {
                yyjson_doc_free(doc);
            }
        } else if (idv && method[0] != '\0') {
            /* ServerRequest (approvals / requestUserInput) */
            if (as->on_request) {
                as->on_request(as->cb_ctx, idv, method, yyjson_obj_get(root, "params"));
            }
            yyjson_doc_free(doc);
        } else if (method[0] != '\0') {
            /* ServerNotification */
            if (as->on_notify) {
                as->on_notify(as->cb_ctx, method, yyjson_obj_get(root, "params"));
            }
            yyjson_doc_free(doc);
        } else {
            yyjson_doc_free(doc);
        }
    }

    teardown_transport_fds(as, true);
    return NULL;
}

static RelayStatus perform_initialize_handshake(CodexAppServer *as) {
    yyjson_mut_doc *pdoc = yyjson_mut_doc_new(NULL);
    if (!pdoc) {
        return STATUS_ERR_NOMEM;
    }
    yyjson_mut_val *p = yyjson_mut_obj(pdoc);
    yyjson_mut_doc_set_root(pdoc, p);
    yyjson_mut_val *ci = yyjson_mut_obj_add_obj(pdoc, p, "clientInfo");
    yyjson_mut_obj_add_str(pdoc, ci, "name", "fastcontrol");
    yyjson_mut_obj_add_str(pdoc, ci, "title", "fastcontrol");
    yyjson_mut_obj_add_str(pdoc, ci, "version", RELAY_VERSION_STR);
    yyjson_mut_val *cap = yyjson_mut_obj_add_obj(pdoc, p, "capabilities");
    yyjson_mut_obj_add_bool(pdoc, cap, "experimentalApi", true);

    AppServerResponse resp;
    RelayStatus st = codex_appserver_call(as, "initialize", p, APPSRV_INIT_TIMEOUT_MS, &resp);
    appserver_response_free(&resp);
    yyjson_mut_doc_free(pdoc);
    if (st != STATUS_OK) {
        return st;
    }

    return codex_appserver_notify(as, "initialized", NULL);
}

static void connect_enter(CodexAppServer *as) {
    pthread_mutex_lock(&as->mu);
    while (as->connecting) {
        pthread_cond_wait(&as->connect_cv, &as->mu);
    }
    as->connecting = true;
    pthread_mutex_unlock(&as->mu);
}

static void connect_leave(CodexAppServer *as) {
    pthread_mutex_lock(&as->mu);
    as->connecting = false;
    pthread_cond_broadcast(&as->connect_cv);
    pthread_mutex_unlock(&as->mu);
}

static void stop_reader_if_running_unlocked(CodexAppServer *as) {
    pthread_mutex_lock(&as->mu);
    bool was_running = as->reader_running;
    as->stop_requested = true;
    as->notify_reset_on_drop = false;
    int ws_fd = as->ws_fd;
    if (ws_fd >= 0) {
        (void)shutdown(ws_fd, SHUT_RDWR);
    }
    fail_all_pending_locked(as);
    pthread_mutex_unlock(&as->mu);

    wake_signal(as);

    if (was_running) {
        (void)pthread_join(as->reader_thread, NULL);
        pthread_mutex_lock(&as->mu);
        as->reader_running = false;
        pthread_mutex_unlock(&as->mu);
    }
    teardown_transport_fds(as, false);
    strbuf_free(&as->rx_buf);
    strbuf_init(&as->rx_buf);
    wake_drain(as);
}

/* ============================================================================
 * Public AppServer API
 * ============================================================================ */

void appserver_response_free(AppServerResponse *resp) {
    if (!resp) {
        return;
    }
    if (resp->doc) {
        yyjson_doc_free(resp->doc);
    }
    memset(resp, 0, sizeof(*resp));
}

CodexAppServer *codex_appserver_create(const char *daemon_sock_path,
                                            const char *codex_bin_path,
                                            const char *home_dir,
                                            AppServerNotifyFn on_notify,
                                            AppServerRequestFn on_request,
                                            AppServerResetFn on_reset,
                                            void *cb_ctx) {
    CodexAppServer *as = (CodexAppServer *)calloc(1, sizeof(CodexAppServer));
    if (!as) {
        return NULL;
    }
    if (daemon_sock_path && daemon_sock_path[0] != '\0') {
        snprintf(as->daemon_sock_path, sizeof(as->daemon_sock_path), "%s", daemon_sock_path);
    }
    if (codex_bin_path && codex_bin_path[0] != '\0') {
        snprintf(as->codex_bin_path, sizeof(as->codex_bin_path), "%s", codex_bin_path);
    }
    if (home_dir && home_dir[0] != '\0') {
        snprintf(as->home_dir, sizeof(as->home_dir), "%s", home_dir);
    }
    as->on_notify = on_notify;
    as->on_request = on_request;
    as->on_reset = on_reset;
    as->cb_ctx = cb_ctx;
    as->ws_fd = -1;
    as->stdio_in_fd = -1;
    as->stdio_out_fd = -1;
    as->wake_pipe[0] = -1;
    as->wake_pipe[1] = -1;
    atomic_init(&as->mode_atomic, (int)APPSRV_NONE);
    strbuf_init(&as->rx_buf);

#ifdef _WIN32
    if (fc_wakeup_pipe(as->wake_pipe) != 0) {
#else
    if (pipe(as->wake_pipe) != 0) {
#endif
        free(as);
        return NULL;
    }
    (void)set_cloexec(as->wake_pipe[0]);
    (void)set_cloexec(as->wake_pipe[1]);
    (void)set_nonblock(as->wake_pipe[0]);
    (void)set_nonblock(as->wake_pipe[1]);

    pthread_mutex_init(&as->write_mu, NULL);
    pthread_mutex_init(&as->mu, NULL);
    pthread_cond_init(&as->connect_cv, NULL);
    return as;
}

AppServerMode codex_appserver_mode(const CodexAppServer *as) {
    if (!as) {
        return APPSRV_NONE;
    }
    return (AppServerMode)atomic_load(&as->mode_atomic);
}

pid_t codex_appserver_stdio_pid(const CodexAppServer *as) {
    if (!as) {
        return 0;
    }
    CodexAppServer *mut = (CodexAppServer *)as;
    pthread_mutex_lock(&mut->mu);
    pid_t pid = mut->stdio_pid;
    pthread_mutex_unlock(&mut->mu);
    return pid;
}

bool codex_appserver_daemon_socket_exists(const CodexAppServer *as) {
#ifdef _WIN32
    (void)as;
    return false;
#else
    if (!as || as->daemon_sock_path[0] == '\0') {
        return false;
    }
    struct stat st;
    return stat(as->daemon_sock_path, &st) == 0 && S_ISSOCK(st.st_mode);
#endif
}

RelayStatus codex_appserver_connect_daemon(CodexAppServer *as) {
    if (!as || as->daemon_sock_path[0] == '\0') {
        return STATUS_ERR_INVALID;
    }
    connect_enter(as);

    if (codex_appserver_mode(as) == APPSRV_DAEMON_WS) {
        connect_leave(as);
        return STATUS_OK;
    }

    if (!codex_appserver_daemon_socket_exists(as)) {
        connect_leave(as);
        return STATUS_ERR_NOT_FOUND;
    }

    stop_reader_if_running_unlocked(as);

    int fd = dial_unix_socket(as->daemon_sock_path);
    if (fd < 0) {
        connect_leave(as);
        return STATUS_ERR_IO;
    }

    pthread_mutex_lock(&as->mu);
    if (as->shutting_down) {
        pthread_mutex_unlock(&as->mu);
        close(fd);
        connect_leave(as);
        return STATUS_ERR_IO;
    }
    as->stop_requested = false;
    pthread_mutex_unlock(&as->mu);

    RelayStatus hst = ws_client_handshake(as, fd);
    if (hst != STATUS_OK) {
        close(fd);
        strbuf_free(&as->rx_buf);
        strbuf_init(&as->rx_buf);
        connect_leave(as);
        return hst;
    }

    pthread_mutex_lock(&as->mu);
    as->ws_fd = fd;
    as->mode = APPSRV_DAEMON_WS;
    atomic_store(&as->mode_atomic, (int)APPSRV_DAEMON_WS);
    as->notify_reset_on_drop = false;
    as->reader_running = true;
    int trc = pthread_create(&as->reader_thread, NULL, appserver_reader_main, as);
    if (trc != 0) {
        as->reader_running = false;
        as->mode = APPSRV_NONE;
        atomic_store(&as->mode_atomic, (int)APPSRV_NONE);
        as->ws_fd = -1;
    }
    pthread_mutex_unlock(&as->mu);

    if (trc != 0) {
        close(fd);
        connect_leave(as);
        return STATUS_ERR_IO;
    }

    RelayStatus ist = perform_initialize_handshake(as);
    if (ist != STATUS_OK) {
        stop_reader_if_running_unlocked(as);
        connect_leave(as);
        return ist;
    }

    pthread_mutex_lock(&as->mu);
    as->notify_reset_on_drop = true;
    pthread_mutex_unlock(&as->mu);

    connect_leave(as);
    return STATUS_OK;
}

RelayStatus codex_appserver_connect_stdio(CodexAppServer *as) {
    if (!as || as->codex_bin_path[0] == '\0') {
        return STATUS_ERR_NOT_FOUND;
    }
    connect_enter(as);

    AppServerMode cur = codex_appserver_mode(as);
    if (cur == APPSRV_DAEMON_WS || cur == APPSRV_STDIO) {
        connect_leave(as);
        return STATUS_OK;
    }

    stop_reader_if_running_unlocked(as);

    int in_p[2] = {-1, -1};
    int out_p[2] = {-1, -1};
    if (pipe(in_p) != 0 || pipe(out_p) != 0) {
        if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); }
        if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
        connect_leave(as);
        return STATUS_ERR_IO;
    }
    (void)set_cloexec(in_p[0]);
    (void)set_cloexec(in_p[1]);
    (void)set_cloexec(out_p[0]);
    (void)set_cloexec(out_p[1]);

    posix_spawn_file_actions_t actions;
    (void)posix_spawn_file_actions_init(&actions);
    (void)posix_spawn_file_actions_adddup2(&actions, in_p[0], STDIN_FILENO);
    (void)posix_spawn_file_actions_adddup2(&actions, out_p[1], STDOUT_FILENO);
    (void)posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    (void)posix_spawn_file_actions_addclose(&actions, in_p[0]);
    (void)posix_spawn_file_actions_addclose(&actions, in_p[1]);
    (void)posix_spawn_file_actions_addclose(&actions, out_p[0]);
    (void)posix_spawn_file_actions_addclose(&actions, out_p[1]);

    posix_spawnattr_t attr;
    (void)posix_spawnattr_init(&attr);
#ifdef _WIN32
    short flags = POSIX_SPAWN_SETPGROUP;
    (void)posix_spawnattr_setflags(&attr, flags);
    (void)posix_spawnattr_setpgroup(&attr, 0);
#else
    sigset_t sigdef;
    sigemptyset(&sigdef);
    sigaddset(&sigdef, SIGPIPE);
    short flags = POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    (void)posix_spawnattr_setflags(&attr, flags);
    (void)posix_spawnattr_setpgroup(&attr, 0);
    (void)posix_spawnattr_setsigdefault(&attr, &sigdef);
#endif

    char *argv[] = {
        as->codex_bin_path,
        (char *)"app-server",
        (char *)"--listen",
        (char *)"stdio://",
        NULL
    };
    size_t env_cnt = 0;
    char **envp = build_spawn_env(as->home_dir, &env_cnt);

    pid_t pid = 0;
    int rc = posix_spawn(&pid, as->codex_bin_path, &actions, &attr, argv, envp ? envp : environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    free_spawn_env(envp, env_cnt);
    close(in_p[0]);
    close(out_p[1]);

    if (rc != 0) {
        close(in_p[1]);
        close(out_p[0]);
        connect_leave(as);
        return STATUS_ERR_IO;
    }

    pthread_mutex_lock(&as->mu);
    if (as->shutting_down) {
        pthread_mutex_unlock(&as->mu);
        close(in_p[1]);
        close(out_p[0]);
        (void)kill(-pid, SIGKILL);
        int st_reap = 0;
        while (waitpid(pid, &st_reap, 0) < 0 && errno == EINTR) {}
        connect_leave(as);
        return STATUS_ERR_IO;
    }
    as->stop_requested = false;
    as->stdio_in_fd = in_p[1];
    as->stdio_out_fd = out_p[0];
    as->stdio_pid = pid;
    as->mode = APPSRV_STDIO;
    atomic_store(&as->mode_atomic, (int)APPSRV_STDIO);
    as->notify_reset_on_drop = false;
    as->reader_running = true;
    int trc = pthread_create(&as->reader_thread, NULL, appserver_reader_main, as);
    if (trc != 0) {
        as->reader_running = false;
        as->mode = APPSRV_NONE;
        atomic_store(&as->mode_atomic, (int)APPSRV_NONE);
        as->stdio_in_fd = -1;
        as->stdio_out_fd = -1;
        as->stdio_pid = 0;
    }
    pthread_mutex_unlock(&as->mu);

    if (trc != 0) {
        close(in_p[1]);
        close(out_p[0]);
        (void)kill(-pid, SIGKILL);
        int st_reap = 0;
        while (waitpid(pid, &st_reap, 0) < 0 && errno == EINTR) {}
        connect_leave(as);
        return STATUS_ERR_IO;
    }

    RelayStatus ist = perform_initialize_handshake(as);
    if (ist != STATUS_OK) {
        stop_reader_if_running_unlocked(as);
        connect_leave(as);
        return ist;
    }

    pthread_mutex_lock(&as->mu);
    as->notify_reset_on_drop = true;
    pthread_mutex_unlock(&as->mu);

    connect_leave(as);
    return STATUS_OK;
}

RelayStatus codex_appserver_call(CodexAppServer *as,
                                 const char *method,
                                 yyjson_mut_val *params_val,
                                 int timeout_ms,
                                 AppServerResponse *out_resp) {
    if (!as || !method || !out_resp) {
        return STATUS_ERR_INVALID;
    }
    memset(out_resp, 0, sizeof(*out_resp));

    if (timeout_ms <= 0) {
        timeout_ms = 30000;
    }

    RpcPending pending;
    memset(&pending, 0, sizeof(pending));
    pthread_cond_init(&pending.cond, NULL);

    pthread_mutex_lock(&as->mu);
    if (as->stop_requested || as->mode == APPSRV_NONE) {
        pthread_mutex_unlock(&as->mu);
        pthread_cond_destroy(&pending.cond);
        snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "Codex App-Server Is Disconnected");
        return STATUS_ERR_IO;
    }
    as->seq++;
    snprintf(pending.id, sizeof(pending.id), "fc-%llu", (unsigned long long)as->seq);
    pending.next = as->pending_head;
    pending.linked = true;
    as->pending_head = &pending;
    pthread_mutex_unlock(&as->mu);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        pthread_mutex_lock(&as->mu);
        if (pending.linked) {
            RpcPending **pp = &as->pending_head;
            while (*pp) {
                if (*pp == &pending) {
                    *pp = pending.next;
                    pending.next = NULL;
                    pending.linked = false;
                    break;
                }
                pp = &(*pp)->next;
            }
        }
        pthread_mutex_unlock(&as->mu);
        pthread_cond_destroy(&pending.cond);
        return STATUS_ERR_NOMEM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_strcpy(doc, root, "id", pending.id);
    yyjson_mut_obj_add_strcpy(doc, root, "method", method);
    if (params_val) {
        yyjson_mut_val *pcopy = yyjson_mut_val_mut_copy(doc, params_val);
        if (pcopy) {
            yyjson_mut_obj_add_val(doc, root, "params", pcopy);
        }
    } else {
        (void)yyjson_mut_obj_add_obj(doc, root, "params");
    }

    RelayStatus wst = appserver_write_json(as, doc);
    yyjson_mut_doc_free(doc);
    if (wst != STATUS_OK) {
        pthread_mutex_lock(&as->mu);
        if (pending.linked) {
            RpcPending **pp = &as->pending_head;
            while (*pp) {
                if (*pp == &pending) {
                    *pp = pending.next;
                    pending.next = NULL;
                    pending.linked = false;
                    break;
                }
                pp = &(*pp)->next;
            }
        }
        yyjson_doc *late = pending.resp_doc;
        pending.resp_doc = NULL;
        pthread_mutex_unlock(&as->mu);
        if (late) {
            yyjson_doc_free(late);
        }
        pthread_cond_destroy(&pending.cond);
        snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "Codex App-Server Write Failed");
        return STATUS_ERR_IO;
    }

    struct timespec deadline;
    timespec_add_ms(&deadline, timeout_ms);

    pthread_mutex_lock(&as->mu);
    while (!pending.done && !pending.closed && !as->stop_requested) {
        int rc = pthread_cond_timedwait(&pending.cond, &as->mu, &deadline);
        if (rc == ETIMEDOUT) {
            break;
        }
    }
    if (pending.linked) {
        RpcPending **pp = &as->pending_head;
        while (*pp) {
            if (*pp == &pending) {
                *pp = pending.next;
                pending.next = NULL;
                pending.linked = false;
                break;
            }
            pp = &(*pp)->next;
        }
    }
    bool got = pending.done && pending.resp_doc != NULL;
    bool closed = pending.closed || as->stop_requested;
    yyjson_doc *rdoc = pending.resp_doc;
    pending.resp_doc = NULL;
    pthread_mutex_unlock(&as->mu);
    pthread_cond_destroy(&pending.cond);

    if (!got) {
        if (rdoc) {
            yyjson_doc_free(rdoc);
        }
        if (closed) {
            snprintf(out_resp->error_msg, sizeof(out_resp->error_msg),
                     "Codex Connection Closed. Retry The Message");
            return STATUS_ERR_IO;
        }
        snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "Codex Request Timed Out");
        return STATUS_ERR_TIMEOUT;
    }

    out_resp->doc = rdoc;
    yyjson_val *rroot = yyjson_doc_get_root(rdoc);
    yyjson_val *err_obj = rroot ? yyjson_obj_get(rroot, "error") : NULL;
    if (err_obj && !yyjson_is_null(err_obj)) {
        const char *emsg = "Codex Request Failed";
        if (yyjson_is_obj(err_obj)) {
            yyjson_val *mv = yyjson_obj_get(err_obj, "message");
            if (mv && yyjson_is_str(mv)) {
                emsg = yyjson_get_str(mv);
            }
        } else if (yyjson_is_str(err_obj)) {
            emsg = yyjson_get_str(err_obj);
        }
        char *clean = utf8_sanitize(emsg, strlen(emsg), NULL);
        snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "%s", clean ? clean : emsg);
        free(clean);
        out_resp->ok = false;
        return STATUS_ERR_PROTO;
    }

    out_resp->result = rroot ? yyjson_obj_get(rroot, "result") : NULL;
    out_resp->ok = true;
    return STATUS_OK;
}

RelayStatus codex_appserver_notify(CodexAppServer *as,
                                   const char *method,
                                   yyjson_mut_val *params_val) {
    if (!as || !method) {
        return STATUS_ERR_INVALID;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return STATUS_ERR_NOMEM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_strcpy(doc, root, "method", method);
    if (params_val) {
        yyjson_mut_val *pcopy = yyjson_mut_val_mut_copy(doc, params_val);
        if (pcopy) {
            yyjson_mut_obj_add_val(doc, root, "params", pcopy);
        }
    }
    RelayStatus st = appserver_write_json(as, doc);
    yyjson_mut_doc_free(doc);
    return st;
}

RelayStatus codex_appserver_reply_raw_id(CodexAppServer *as,
                                         yyjson_val *raw_id_val,
                                         yyjson_mut_val *result_val) {
    if (!as || !raw_id_val) {
        return STATUS_ERR_INVALID;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return STATUS_ERR_NOMEM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_val *id_copy = yyjson_val_mut_copy(doc, raw_id_val);
    if (!id_copy) {
        yyjson_mut_doc_free(doc);
        return STATUS_ERR_NOMEM;
    }
    yyjson_mut_obj_add_val(doc, root, "id", id_copy);
    if (result_val) {
        yyjson_mut_val *rcopy = yyjson_mut_val_mut_copy(doc, result_val);
        if (rcopy) {
            yyjson_mut_obj_add_val(doc, root, "result", rcopy);
        }
    } else {
        (void)yyjson_mut_obj_add_obj(doc, root, "result");
    }
    RelayStatus st = appserver_write_json(as, doc);
    yyjson_mut_doc_free(doc);
    return st;
}

void codex_appserver_stop(CodexAppServer *as) {
    if (!as) {
        return;
    }
    /* Immediately wake any in-flight handshake or reader before waiting for connecting */
    pthread_mutex_lock(&as->mu);
    as->shutting_down = true;
    as->stop_requested = true;
    as->notify_reset_on_drop = false;
    if (as->ws_fd >= 0) {
        (void)shutdown(as->ws_fd, SHUT_RDWR);
    }
    fail_all_pending_locked(as);
    pthread_mutex_unlock(&as->mu);
    wake_signal(as);

    connect_enter(as);
    stop_reader_if_running_unlocked(as);
    connect_leave(as);
}

void codex_appserver_destroy(CodexAppServer *as) {
    if (!as) {
        return;
    }
    codex_appserver_stop(as);
    if (as->wake_pipe[0] >= 0) {
        close(as->wake_pipe[0]);
    }
    if (as->wake_pipe[1] >= 0) {
        close(as->wake_pipe[1]);
    }
    strbuf_free(&as->rx_buf);
    pthread_cond_destroy(&as->connect_cv);
    pthread_mutex_destroy(&as->mu);
    pthread_mutex_destroy(&as->write_mu);
    free(as);
}

/* ============================================================================
 * Native Writer-Lock & macOS proc_pidinfo Detector (zero lsof spawns)
 * ============================================================================ */

static void resolve_pid_name(pid_t pid, char *out, size_t cap) {
    if (!out || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (pid <= 0) {
        return;
    }
#ifdef __APPLE__
    char buf[256];
    memset(buf, 0, sizeof(buf));
    if (proc_name(pid, buf, (uint32_t)sizeof(buf)) > 0 && buf[0] != '\0') {
        snprintf(out, cap, "%s", buf);
        return;
    }
    char path[PROC_PIDPATHINFO_MAXSIZE];
    memset(path, 0, sizeof(path));
    if (proc_pidpath(pid, path, (uint32_t)sizeof(path)) > 0 && path[0] != '\0') {
        const char *base = strrchr(path, '/');
        snprintf(out, cap, "%s", base ? base + 1 : path);
    }
#else
    (void)pid;
#endif
}

bool codex_probe_open_writers(const char *const *paths,
                                 const struct stat *stats,
                                 size_t count,
                                 bool *out_alive) {
    if (!paths || !stats || !out_alive || count == 0) {
        return false;
    }
    memset(out_alive, 0, count * sizeof(bool));

#ifdef __APPLE__
    int bytes_needed = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (bytes_needed <= 0) {
        return false;
    }
    size_t max_pids = (size_t)bytes_needed / sizeof(pid_t) + 64u;
    pid_t *pids = (pid_t *)calloc(max_pids, sizeof(pid_t));
    if (!pids) {
        return false;
    }
    int actual_bytes = proc_listpids(PROC_ALL_PIDS, 0, pids, (int)(max_pids * sizeof(pid_t)));
    if (actual_bytes <= 0) {
        free(pids);
        return false;
    }
    size_t pid_count = (size_t)actual_bytes / sizeof(pid_t);
    pid_t self_pid = getpid();
    size_t found_count = 0;

    for (size_t pi = 0; pi < pid_count && found_count < count; pi++) {
        pid_t pid = pids[pi];
        if (pid <= 0 || pid == self_pid) {
            continue;
        }
        int fd_bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
        if (fd_bytes <= 0) {
            continue;
        }
        struct proc_fdinfo *fds = (struct proc_fdinfo *)malloc((size_t)fd_bytes);
        if (!fds) {
            continue;
        }
        int got_bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, fd_bytes);
        if (got_bytes > 0) {
            size_t fd_cnt = (size_t)got_bytes / sizeof(struct proc_fdinfo);
            for (size_t fi = 0; fi < fd_cnt && found_count < count; fi++) {
                if (fds[fi].proc_fdtype != PROX_FDTYPE_VNODE) {
                    continue;
                }
                struct vnode_fdinfowithpath vi;
                int vrc = proc_pidfdinfo(pid, fds[fi].proc_fd, PROC_PIDFDVNODEPATHINFO,
                                         &vi, (int)sizeof(vi));
                if (vrc != (int)sizeof(vi)) {
                    continue;
                }
                if ((vi.pfi.fi_openflags & FWRITE) == 0) {
                    continue;
                }
                for (size_t ti = 0; ti < count; ti++) {
                    if (!out_alive[ti] &&
                        (uint64_t)stats[ti].st_ino == vi.pvip.vip_vi.vi_stat.vst_ino &&
                        (uint32_t)stats[ti].st_dev == vi.pvip.vip_vi.vi_stat.vst_dev) {
                        out_alive[ti] = true;
                        found_count++;
                    }
                }
            }
        }
        free(fds);
    }
    free(pids);
    return true;
#else
    (void)paths;
    (void)stats;
    return false;
#endif
}

static bool find_vnode_owner_pid(const struct stat *target_st, bool require_write, pid_t *out_pid) {
    *out_pid = 0;
#ifdef __APPLE__
    int bytes_needed = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (bytes_needed <= 0) {
        return false;
    }
    size_t max_pids = (size_t)bytes_needed / sizeof(pid_t) + 64u;
    pid_t *pids = (pid_t *)calloc(max_pids, sizeof(pid_t));
    if (!pids) {
        return false;
    }
    int actual_bytes = proc_listpids(PROC_ALL_PIDS, 0, pids, (int)(max_pids * sizeof(pid_t)));
    if (actual_bytes <= 0) {
        free(pids);
        return false;
    }
    size_t pid_count = (size_t)actual_bytes / sizeof(pid_t);
    pid_t self_pid = getpid();

    for (size_t pi = 0; pi < pid_count; pi++) {
        pid_t pid = pids[pi];
        if (pid <= 0 || pid == self_pid) {
            continue;
        }
        int fd_bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
        if (fd_bytes <= 0) {
            continue;
        }
        struct proc_fdinfo *fds = (struct proc_fdinfo *)malloc((size_t)fd_bytes);
        if (!fds) {
            continue;
        }
        int got_bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, fd_bytes);
        if (got_bytes > 0) {
            size_t fd_cnt = (size_t)got_bytes / sizeof(struct proc_fdinfo);
            for (size_t fi = 0; fi < fd_cnt; fi++) {
                if (fds[fi].proc_fdtype != PROX_FDTYPE_VNODE) {
                    continue;
                }
                struct vnode_fdinfowithpath vi;
                int vrc = proc_pidfdinfo(pid, fds[fi].proc_fd, PROC_PIDFDVNODEPATHINFO,
                                         &vi, (int)sizeof(vi));
                if (vrc != (int)sizeof(vi)) {
                    continue;
                }
                if (require_write && (vi.pfi.fi_openflags & FWRITE) == 0) {
                    continue;
                }
                if ((uint64_t)target_st->st_ino == vi.pvip.vip_vi.vi_stat.vst_ino &&
                    (uint32_t)target_st->st_dev == vi.pvip.vip_vi.vi_stat.vst_dev) {
                    *out_pid = pid;
                    free(fds);
                    free(pids);
                    return true;
                }
            }
        }
        free(fds);
    }
    free(pids);
    return false;
#else
    (void)target_st;
    (void)require_write;
    return false;
#endif
}

bool codex_check_writer_lock(const char *codex_home,
                                const char *thread_id,
                                const char *rollout_path,
                                CodexLockInfo *out) {
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    /* 1. Check ~/.codex/thread-writer-locks/<thread_id>.lock via fcntl(F_GETLK) + flock */
    if (codex_home && codex_home[0] != '\0' && thread_id && thread_id[0] != '\0') {
        bool safe_id = true;
        for (const char *p = thread_id; *p != '\0'; p++) {
            if (*p == '/' || *p == '\\') {
                safe_id = false;
                break;
            }
        }
        if (safe_id) {
            snprintf(out->lock_path, sizeof(out->lock_path),
                     "%s/thread-writer-locks/%s.lock", codex_home, thread_id);
            struct stat lst;
            if (stat(out->lock_path, &lst) == 0 && S_ISREG(lst.st_mode)) {
#ifdef _WIN32
                HANDLE lh = CreateFileA(
                    out->lock_path,
                    GENERIC_WRITE,
                    0,
                    NULL,
                    OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL,
                    NULL
                );
                if (lh == INVALID_HANDLE_VALUE) {
                    if (GetLastError() == ERROR_SHARING_VIOLATION) {
                        out->locked = true;
                    }
                } else {
                    CloseHandle(lh);
                }
#else
                int fd = open(out->lock_path, O_RDWR | O_CLOEXEC);
                if (fd < 0) {
                    fd = open(out->lock_path, O_RDONLY | O_CLOEXEC);
                }
                if (fd >= 0) {
                    struct flock fl;
                    memset(&fl, 0, sizeof(fl));
                    fl.l_type = F_WRLCK;
                    fl.l_whence = SEEK_SET;
                    fl.l_start = 0;
                    fl.l_len = 0;
                    if (fcntl(fd, F_GETLK, &fl) == 0 && fl.l_type != F_UNLCK) {
                        out->locked = true;
                        out->owner_pid = fl.l_pid;
                    }
                    if (!out->locked) {
                        if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
                            if (errno == EWOULDBLOCK || errno == EAGAIN) {
                                out->locked = true;
                            }
                        } else {
                            (void)flock(fd, LOCK_UN);
                        }
                    }
                    close(fd);
                }
                if (out->locked && out->owner_pid <= 0) {
                    pid_t found_pid = 0;
                    if (find_vnode_owner_pid(&lst, false, &found_pid)) {
                        out->owner_pid = found_pid;
                    }
                }
#endif
            }
        }
    }

    /* 2. Check active external writer FD on the rollout file via macOS proc_pidinfo */
    if (!out->locked && rollout_path && rollout_path[0] != '\0') {
        struct stat rst;
        if (stat(rollout_path, &rst) == 0 && S_ISREG(rst.st_mode)) {
            pid_t found_pid = 0;
            if (find_vnode_owner_pid(&rst, true, &found_pid)) {
                out->locked = true;
                out->owner_pid = found_pid;
            }
        }
    }

    if (out->locked) {
        if (out->owner_pid > 0) {
            resolve_pid_name(out->owner_pid, out->owner_app, sizeof(out->owner_app));
        }
        if (out->owner_app[0] == '\0') {
            snprintf(out->owner_app, sizeof(out->owner_app), "Codex");
        }
    }
    return out->locked;
}
