/*
 * fastcontrol: Antigravity Daemon Discovery & Loopback Connect-RPC Client
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#define __STDC_WANT_LIB_EXT1__ 1

#include "antigravity_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/evp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

/* --- Secure memory handling --- */

void agy_secure_zero(void *ptr, size_t len) {
    if (!ptr || len == 0u) {
        return;
    }
#if defined(_WIN32)
    SecureZeroMemory(ptr, len);
#elif defined(__STDC_LIB_EXT1__) || defined(__APPLE__)
    (void)memset_s(ptr, len, 0, len);
#else
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len-- > 0u) {
        *p++ = 0u;
    }
#endif
}

void agy_redact_secret(char *buf, const char *secret, size_t secret_len) {
    if (!buf || !secret || secret_len == 0u) {
        return;
    }
    char *hit = strstr(buf, secret);
    while (hit) {
        for (size_t i = 0u; i < secret_len; i++) {
            hit[i] = '*';
        }
        hit = strstr(hit + secret_len, secret);
    }
}

void agy_daemon_info_clear(AgyDaemonInfo *info) {
    if (!info) {
        return;
    }
    if (info->csrf_token) {
        agy_secure_zero(info->csrf_token, info->csrf_token_len);
        free(info->csrf_token);
    }
    agy_secure_zero(info, sizeof(*info));
}

bool agy_daemon_info_copy(AgyDaemonInfo *dst, const AgyDaemonInfo *src) {
    if (!dst || !src) {
        return false;
    }
    agy_daemon_info_clear(dst);
    dst->pid = src->pid;
    dst->http_port = src->http_port;
    (void)snprintf(dst->subclient_type, sizeof(dst->subclient_type), "%s", src->subclient_type);
    (void)snprintf(dst->ls_version, sizeof(dst->ls_version), "%s", src->ls_version);
    dst->mtime_ns = src->mtime_ns;
    if (src->csrf_token && src->csrf_token_len > 0u) {
        dst->csrf_token = (char *)malloc(src->csrf_token_len + 1u);
        if (!dst->csrf_token) {
            agy_daemon_info_clear(dst);
            return false;
        }
        memcpy(dst->csrf_token, src->csrf_token, src->csrf_token_len);
        dst->csrf_token[src->csrf_token_len] = '\0';
        dst->csrf_token_len = src->csrf_token_len;
    }
    return true;
}

static bool agy_header_token_safe(const char *s, size_t len) {
    if (!s || len == 0u) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x21u || c > 0x7eu) {
            return false;
        }
    }
    return true;
}

static bool agy_stop_requested(const atomic_bool *stop_flag) {
    return stop_flag && atomic_load_explicit(stop_flag, memory_order_acquire);
}

static int agy_compare_semver(const char *a, const char *b) {
    const char *pa = a ? a : "";
    const char *pb = b ? b : "";
    while (*pa != '\0' || *pb != '\0') {
        unsigned long va = 0ul;
        unsigned long vb = 0ul;
        while (*pa != '\0' && !isdigit((unsigned char)*pa)) {
            pa++;
        }
        while (*pb != '\0' && !isdigit((unsigned char)*pb)) {
            pb++;
        }
        while (isdigit((unsigned char)*pa)) {
            if (va < 100000000ul) {
                va = va * 10ul + (unsigned long)(*pa - '0');
            }
            pa++;
        }
        while (isdigit((unsigned char)*pb)) {
            if (vb < 100000000ul) {
                vb = vb * 10ul + (unsigned long)(*pb - '0');
            }
            pb++;
        }
        if (va != vb) {
            return va > vb ? 1 : -1;
        }
        if (*pa == '.') {
            pa++;
        }
        if (*pb == '.') {
            pb++;
        }
    }
    return 0;
}

/* --- Non-blocking loopback TCP connect --- */

int agy_connect_loopback(
    uint16_t port,
    int timeout_ms,
    int wake_fd,
    const atomic_bool *stop_flag
) {
    if (port == 0u || agy_stop_requested(stop_flag)) {
        return -1;
    }
    if (timeout_ms <= 0) {
        timeout_ms = 1000;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    int fd_flags = fcntl(fd, F_GETFD, 0);
    if (fd_flags >= 0) {
        (void)fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
    }
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, (socklen_t)sizeof(one));
    }
#endif
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        close(fd);
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    int rc = connect(fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr));
    if (rc == 0) {
        return fd;
    }
    if (errno != EINPROGRESS) {
        close(fd);
        return -1;
    }

    uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
    for (;;) {
        if (agy_stop_requested(stop_flag)) {
            close(fd);
            return -1;
        }
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            close(fd);
            return -1;
        }
        uint64_t rem = deadline - now;
        int wait_ms = rem > 250u ? 250 : (int)rem;

        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0].fd = fd;
        pfds[0].events = POLLOUT;
        pfds[0].revents = 0;
        if (wake_fd >= 0) {
            pfds[1].fd = wake_fd;
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }

        int prc = poll(pfds, nfds, wait_ms);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        if (prc == 0) {
            continue;
        }
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            close(fd);
            return -1;
        }
        if ((pfds[0].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
            int so_err = 0;
            socklen_t so_len = (socklen_t)sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) == 0 && so_err == 0) {
                return fd;
            }
            close(fd);
            return -1;
        }
    }
}

/* --- Daemon discovery (~/.gemini/antigravity/daemon JSON files) --- */

static bool agy_candidate_better(const AgyDaemonInfo *cand, const AgyDaemonInfo *best) {
    bool cand_hub = (strcmp(cand->subclient_type, "hub") == 0);
    bool best_hub = (strcmp(best->subclient_type, "hub") == 0);
    if (cand_hub != best_hub) {
        return cand_hub;
    }
    if (cand->mtime_ns != best->mtime_ns) {
        return cand->mtime_ns > best->mtime_ns;
    }
    int vcmp = agy_compare_semver(cand->ls_version, best->ls_version);
    if (vcmp != 0) {
        return vcmp > 0;
    }
    return cand->http_port > best->http_port;
}

static bool agy_ends_with(const char *s, const char *suffix) {
    if (!s || !suffix) {
        return false;
    }
    size_t slen = strlen(s);
    size_t suflen = strlen(suffix);
    return slen >= suflen && memcmp(s + slen - suflen, suffix, suflen) == 0;
}

bool agy_discover_daemon_dir(
    const char *daemon_dir,
    int connect_timeout_ms,
    AgyDaemonInfo *out_info
) {
    if (!daemon_dir || daemon_dir[0] == '\0' || !out_info) {
        return false;
    }
    agy_daemon_info_clear(out_info);
    if (connect_timeout_ms <= 0) {
        connect_timeout_ms = 500;
    }

    DIR *dir = opendir(daemon_dir);
    if (!dir) {
        return false;
    }

    AgyDaemonInfo best;
    memset(&best, 0, sizeof(best));
    bool found = false;

    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        if (name[0] == '.' || !agy_ends_with(name, ".json")) {
            continue;
        }

        char path[PATH_MAX];
        int pn = snprintf(path, sizeof(path), "%s/%s", daemon_dir, name);
        if (pn < 0 || (size_t)pn >= sizeof(path)) {
            continue;
        }

        struct stat st;
        if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        if (st.st_size <= 0 || (uint64_t)st.st_size > AGY_MAX_DAEMON_FILE_BYTES) {
            continue;
        }

        uint8_t *raw_buf = NULL;
        size_t raw_len = 0u;
        if (!read_file_bounded(path, AGY_MAX_DAEMON_FILE_BYTES, &raw_buf, &raw_len) || !raw_buf || raw_len == 0u) {
            free(raw_buf);
            continue;
        }
        /* Parse in-situ so wiping raw_buf scrubs csrfToken bytes from heap before free. */
        char *insitu = (char *)malloc(raw_len + YYJSON_PADDING_SIZE);
        if (!insitu) {
            volatile unsigned char *vp = (volatile unsigned char *)raw_buf;
            for (size_t zi = 0u; zi < raw_len; zi++) vp[zi] = 0u;
            free(raw_buf);
            continue;
        }
        memcpy(insitu, raw_buf, raw_len);
        memset(insitu + raw_len, 0, YYJSON_PADDING_SIZE);
        {
            volatile unsigned char *vp = (volatile unsigned char *)raw_buf;
            for (size_t zi = 0u; zi < raw_len; zi++) vp[zi] = 0u;
        }
        free(raw_buf);

        yyjson_doc *doc = yyjson_read_opts(insitu, raw_len, YYJSON_READ_INSITU, NULL, NULL);
        if (!doc) {
            volatile unsigned char *vp = (volatile unsigned char *)insitu;
            for (size_t zi = 0u; zi < raw_len; zi++) vp[zi] = 0u;
            free(insitu);
            continue;
        }
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (!yyjson_is_obj(root)) {
            yyjson_doc_free(doc);
            volatile unsigned char *vp = (volatile unsigned char *)insitu;
            for (size_t zi = 0u; zi < raw_len; zi++) vp[zi] = 0u;
            free(insitu);
            continue;
        }

        yyjson_val *v_pid = yyjson_obj_get(root, "pid");
        yyjson_val *v_port = yyjson_obj_get(root, "httpPort");
        yyjson_val *v_csrf = yyjson_obj_get(root, "csrfToken");
        yyjson_val *v_sub = yyjson_obj_get(root, "subclientType");
        yyjson_val *v_ver = yyjson_obj_get(root, "lsVersion");

        if (!yyjson_is_int(v_pid) || !yyjson_is_int(v_port) || !yyjson_is_str(v_csrf)) {
            yyjson_doc_free(doc);
            volatile unsigned char *vp = (volatile unsigned char *)insitu;
            for (size_t zi = 0u; zi < raw_len; zi++) vp[zi] = 0u;
            free(insitu);
            continue;
        }

        int64_t pid64 = yyjson_get_sint(v_pid);
        int64_t port64 = yyjson_get_sint(v_port);
        const char *csrf_str = yyjson_get_str(v_csrf);
        size_t csrf_len = yyjson_get_len(v_csrf);

        if (pid64 <= 0 || pid64 > INT32_MAX || port64 <= 0 || port64 > 65535 ||
            !agy_header_token_safe(csrf_str, csrf_len)) {
            yyjson_doc_free(doc);
            volatile unsigned char *vp = (volatile unsigned char *)insitu;
            for (size_t zi = 0u; zi < raw_len; zi++) vp[zi] = 0u;
            free(insitu);
            continue;
        }

        pid_t pid = (pid_t)pid64;
        uint16_t port = (uint16_t)port64;

        /* Verify BOTH process liveness AND loopback TCP reachability */
        if (kill(pid, 0) != 0) {
            yyjson_doc_free(doc);
            volatile unsigned char *vp = (volatile unsigned char *)insitu;
            for (size_t zi = 0u; zi < raw_len; zi++) vp[zi] = 0u;
            free(insitu);
            continue;
        }
        int probe_fd = agy_connect_loopback(port, connect_timeout_ms, -1, NULL);
        if (probe_fd < 0) {
            yyjson_doc_free(doc);
            volatile unsigned char *vp = (volatile unsigned char *)insitu;
            for (size_t zi = 0u; zi < raw_len; zi++) vp[zi] = 0u;
            free(insitu);
            continue;
        }
        close(probe_fd);

        AgyDaemonInfo cand;
        memset(&cand, 0, sizeof(cand));
        cand.pid = pid;
        cand.http_port = port;
        cand.mtime_ns = STAT_MTIME_SEC(st) * 1000000000LL + STAT_MTIME_NSEC(st);
        const char *sub_str = yyjson_is_str(v_sub) ? yyjson_get_str(v_sub) : NULL;
        if (sub_str && sub_str[0] != '\0') {
            (void)snprintf(cand.subclient_type, sizeof(cand.subclient_type), "%s", sub_str);
        } else if (strncmp(name, "hub_", 4u) == 0) {
            (void)snprintf(cand.subclient_type, sizeof(cand.subclient_type), "hub");
        } else if (strncmp(name, "cli_", 4u) == 0) {
            (void)snprintf(cand.subclient_type, sizeof(cand.subclient_type), "cli");
        }

        if (yyjson_is_str(v_ver)) {
            (void)snprintf(cand.ls_version, sizeof(cand.ls_version), "%s", yyjson_get_str(v_ver));
        }

        cand.csrf_token = (char *)malloc(csrf_len + 1u);
        if (cand.csrf_token) {
            memcpy(cand.csrf_token, csrf_str, csrf_len);
            cand.csrf_token[csrf_len] = '\0';
            cand.csrf_token_len = csrf_len;
        }
        yyjson_doc_free(doc);
        {
            volatile unsigned char *vp = (volatile unsigned char *)insitu;
            for (size_t zi = 0u; zi < raw_len; zi++) vp[zi] = 0u;
        }
        free(insitu);

        if (!cand.csrf_token) {
            continue;
        }

        if (!found || agy_candidate_better(&cand, &best)) {
            agy_daemon_info_clear(&best);
            best = cand;
            found = true;
        } else {
            agy_daemon_info_clear(&cand);
        }
    }

    closedir(dir);

    if (found) {
        *out_info = best;
        return true;
    }
    return false;
}

bool agy_discover_daemon(
    const char *home_dir,
    int connect_timeout_ms,
    AgyDaemonInfo *out_info
) {
    if (!home_dir || home_dir[0] == '\0' || !out_info) {
        return false;
    }
    char daemon_dir[PATH_MAX];
    int n = snprintf(daemon_dir, sizeof(daemon_dir), "%s/.gemini/antigravity/daemon", home_dir);
    if (n < 0 || (size_t)n >= sizeof(daemon_dir)) {
        return false;
    }
    return agy_discover_daemon_dir(daemon_dir, connect_timeout_ms, out_info);
}

/* --- Non-blocking socket I/O helpers with wake_fd & stop_flag --- */

static RelayStatus agy_write_all(
    int fd,
    const uint8_t *buf,
    size_t len,
    uint64_t deadline_ms,
    int wake_fd,
    const atomic_bool *stop_flag
) {
    size_t sent = 0u;
    while (sent < len) {
        if (agy_stop_requested(stop_flag)) {
            return STATUS_ERR_IO;
        }
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = monotonic_ms();
            if (now >= deadline_ms) {
                return STATUS_ERR_TIMEOUT;
            }
            uint64_t rem = deadline_ms - now;
            int wait_ms = rem > 250u ? 250 : (int)rem;

            struct pollfd pfds[2];
            nfds_t nfds = 1;
            pfds[0].fd = fd;
            pfds[0].events = POLLOUT;
            pfds[0].revents = 0;
            if (wake_fd >= 0) {
                pfds[1].fd = wake_fd;
                pfds[1].events = POLLIN;
                pfds[1].revents = 0;
                nfds = 2;
            }
            int prc = poll(pfds, nfds, wait_ms);
            if (prc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return STATUS_ERR_IO;
            }
            if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                return STATUS_ERR_IO;
            }
            if ((pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                return STATUS_ERR_IO;
            }
            continue;
        }
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

/* Read into buf up to cap. Returns >0 bytes read, 0 on EOF, -1 on error,
 * -2 on deadline timeout/cancel, -3 on non-deadline idle poll tick (60ms). */
static ssize_t agy_read_some(
    int fd,
    uint8_t *buf,
    size_t cap,
    bool has_deadline,
    uint64_t deadline_ms,
    int wake_fd,
    const atomic_bool *stop_flag
) {
    for (;;) {
        if (agy_stop_requested(stop_flag)) {
            return -2;
        }
        ssize_t n = recv(fd, buf, cap, 0);
        if (n > 0) {
            return n;
        }
        if (n == 0) {
            return 0;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            return -1;
        }

        int wait_ms = 60;
        if (has_deadline) {
            uint64_t now = monotonic_ms();
            if (now >= deadline_ms) {
                return -2;
            }
            uint64_t rem = deadline_ms - now;
            wait_ms = rem > 250u ? 250 : (int)rem;
        }

        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        if (wake_fd >= 0) {
            pfds[1].fd = wake_fd;
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }

        int prc = poll(pfds, nfds, wait_ms);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (prc == 0) {
            if (!has_deadline) {
                return -3;
            }
            continue;
        }
        if (nfds == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            return -2;
        }
        if ((pfds[0].revents & (POLLERR | POLLNVAL)) != 0) {
            return -1;
        }
    }
}

/* --- HTTP/1.1 response header parser --- */

typedef struct AgyHttpRespHead {
    int status;
    bool chunked;
    bool has_content_length;
    size_t content_length;
} AgyHttpRespHead;

static bool agy_strncasecmp_eq(const char *a, const char *b, size_t n) {
    for (size_t i = 0u; i < n; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static bool agy_contains_token_ci(const char *haystack, size_t hlen, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0u || hlen < nlen) {
        return false;
    }
    for (size_t i = 0u; i + nlen <= hlen; i++) {
        if (agy_strncasecmp_eq(haystack + i, needle, nlen)) {
            return true;
        }
    }
    return false;
}

static bool agy_parse_strict_size(const char *s, size_t len, size_t max_val, size_t *out) {
    while (len > 0u && (*s == ' ' || *s == '\t')) {
        s++;
        len--;
    }
    while (len > 0u && (s[len - 1u] == ' ' || s[len - 1u] == '\t')) {
        len--;
    }
    if (len == 0u) {
        return false;
    }
    size_t val = 0u;
    for (size_t i = 0u; i < len; i++) {
        if (!isdigit((unsigned char)s[i])) {
            return false;
        }
        size_t d = (size_t)(s[i] - '0');
        if (val > (max_val - d) / 10u) {
            return false;
        }
        val = val * 10u + d;
    }
    *out = val;
    return true;
}

static bool agy_parse_http_head(const char *hdr, size_t hdr_len, AgyHttpRespHead *out) {
    memset(out, 0, sizeof(*out));
    const char *end = hdr + hdr_len;
    const char *crlf = strstr(hdr, "\r\n");
    if (!crlf || crlf > end) {
        return false;
    }
    /* Status line: HTTP/1.1 200 OK */
    if ((size_t)(crlf - hdr) < 12u || strncmp(hdr, "HTTP/1.", 7u) != 0) {
        return false;
    }
    const char *sp = (const char *)memchr(hdr, ' ', (size_t)(crlf - hdr));
    if (!sp || (size_t)(crlf - sp) < 4u) {
        return false;
    }
    while (sp < crlf && *sp == ' ') {
        sp++;
    }
    if ((size_t)(crlf - sp) < 3u ||
        !isdigit((unsigned char)sp[0]) ||
        !isdigit((unsigned char)sp[1]) ||
        !isdigit((unsigned char)sp[2])) {
        return false;
    }
    out->status = (sp[0] - '0') * 100 + (sp[1] - '0') * 10 + (sp[2] - '0');

    const char *line = crlf + 2;
    while (line < end) {
        const char *next = strstr(line, "\r\n");
        if (!next || next > end) {
            next = end;
        }
        size_t llen = (size_t)(next - line);
        if (llen == 0u) {
            break;
        }
        const char *colon = (const char *)memchr(line, ':', llen);
        if (colon) {
            size_t klen = (size_t)(colon - line);
            const char *val = colon + 1;
            size_t vlen = (size_t)(next - val);
            if (klen == 17u && agy_strncasecmp_eq(line, "Transfer-Encoding", 17u)) {
                if (agy_contains_token_ci(val, vlen, "chunked")) {
                    out->chunked = true;
                }
            } else if (klen == 14u && agy_strncasecmp_eq(line, "Content-Length", 14u)) {
                size_t cl = 0u;
                if (agy_parse_strict_size(val, vlen, AGY_MAX_UNARY_BODY_BYTES, &cl)) {
                    out->has_content_length = true;
                    out->content_length = cl;
                } else {
                    return false;
                }
            }
        }
        if (next >= end) {
            break;
        }
        line = next + 2;
    }
    return true;
}

static RelayStatus agy_read_http_headers(
    int fd,
    uint64_t deadline_ms,
    int wake_fd,
    const atomic_bool *stop_flag,
    AgyHttpRespHead *out_head,
    StrBuf *out_leftover
) {
    StrBuf hdr_buf;
    strbuf_init(&hdr_buf);
    strbuf_init(out_leftover);

    uint8_t tmp[4096];
    for (;;) {
        ssize_t n = agy_read_some(fd, tmp, sizeof(tmp), true, deadline_ms, wake_fd, stop_flag);
        if (n == -2) {
            strbuf_free(&hdr_buf);
            return agy_stop_requested(stop_flag) ? STATUS_ERR_IO : STATUS_ERR_TIMEOUT;
        }
        if (n <= 0) {
            strbuf_free(&hdr_buf);
            return STATUS_ERR_IO;
        }
        if (!strbuf_append(&hdr_buf, tmp, (size_t)n)) {
            strbuf_free(&hdr_buf);
            return STATUS_ERR_NOMEM;
        }
        const char *sep = hdr_buf.data ? strstr(hdr_buf.data, "\r\n\r\n") : NULL;
        if (sep) {
            size_t head_len = (size_t)(sep - hdr_buf.data);
            size_t body_off = head_len + 4u;
            if (head_len > AGY_MAX_HTTP_HDR_BYTES) {
                strbuf_free(&hdr_buf);
                return STATUS_ERR_PROTO;
            }
            if (!agy_parse_http_head(hdr_buf.data, head_len, out_head)) {
                strbuf_free(&hdr_buf);
                return STATUS_ERR_PROTO;
            }
            if (body_off < hdr_buf.len) {
                if (!strbuf_append(out_leftover, hdr_buf.data + body_off, hdr_buf.len - body_off)) {
                    strbuf_free(&hdr_buf);
                    return STATUS_ERR_NOMEM;
                }
            }
            strbuf_free(&hdr_buf);
            return STATUS_OK;
        }
        if (hdr_buf.len > AGY_MAX_HTTP_HDR_BYTES) {
            strbuf_free(&hdr_buf);
            return STATUS_ERR_PROTO;
        }
    }
}

/* --- Incremental HTTP/1.1 Chunked + 5-byte Connect Envelope Parser --- */

void agy_stream_parser_init(AgyConnectStreamParser *p, bool chunked) {
    if (!p) {
        return;
    }
    memset(p, 0, sizeof(*p));
    p->chunked = chunked;
    strbuf_init(&p->env_payload);
}

void agy_stream_parser_free(AgyConnectStreamParser *p) {
    if (!p) {
        return;
    }
    strbuf_free(&p->env_payload);
    memset(p, 0, sizeof(*p));
}

static bool agy_parse_hex_chunk_size(const char *line, size_t len, size_t *out) {
    size_t i = 0u;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) {
        i++;
    }
    /* Ignore optional chunk extensions after ';' */
    size_t end = i;
    while (end < len && line[end] != ';' && line[end] != '\r' && line[end] != ' ' && line[end] != '\t') {
        end++;
    }
    if (end == i) {
        return false;
    }
    size_t val = 0u;
    for (size_t k = i; k < end; k++) {
        unsigned char c = (unsigned char)line[k];
        size_t d = 0u;
        if (c >= '0' && c <= '9') {
            d = (size_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = 10u + (size_t)(c - 'a');
        } else if (c >= 'A' && c <= 'F') {
            d = 10u + (size_t)(c - 'A');
        } else {
            return false;
        }
        if (val > (SIZE_MAX - d) / 16u) {
            return false;
        }
        val = (val << 4) | d;
    }
    *out = val;
    return true;
}

static RelayStatus agy_feed_connect_bytes(
    AgyConnectStreamParser *p,
    const uint8_t *data,
    size_t len,
    AgyStreamFrameFn on_frame,
    void *frame_ctx,
    bool *out_stop
) {
    size_t off = 0u;
    while (off < len) {
        if (p->env_hdr_len < 5u) {
            size_t need = 5u - p->env_hdr_len;
            size_t take = (len - off) < need ? (len - off) : need;
            memcpy(p->env_hdr + p->env_hdr_len, data + off, take);
            p->env_hdr_len += take;
            off += take;
            if (p->env_hdr_len < 5u) {
                break;
            }
            p->env_flags = p->env_hdr[0];
            p->env_expected_len =
                ((uint32_t)p->env_hdr[1] << 24) |
                ((uint32_t)p->env_hdr[2] << 16) |
                ((uint32_t)p->env_hdr[3] << 8) |
                ((uint32_t)p->env_hdr[4]);
            if (p->env_expected_len > AGY_MAX_STREAM_FRAME_BYTES) {
                p->proto_error = true;
                return STATUS_ERR_PROTO;
            }
            p->env_payload.len = 0u;
            if (p->env_payload.data) {
                p->env_payload.data[0] = '\0';
            }
            if (p->env_expected_len > 0u) {
                if (!strbuf_reserve(&p->env_payload, (size_t)p->env_expected_len + 1u)) {
                    return STATUS_ERR_NOMEM;
                }
            }
            if (p->env_expected_len == 0u) {
                bool keep_going = true;
                if (on_frame) {
                    keep_going = on_frame(frame_ctx, p->env_flags, "", 0u);
                }
                bool is_end = (p->env_flags == 2u);
                p->env_hdr_len = 0u;
                if (is_end) {
                    p->end_stream_seen = true;
                    if (out_stop) {
                        *out_stop = true;
                    }
                    return STATUS_OK;
                }
                if (!keep_going) {
                    if (out_stop) {
                        *out_stop = true;
                    }
                    return STATUS_OK;
                }
            }
            continue;
        }

        size_t rem = (size_t)p->env_expected_len - p->env_payload.len;
        size_t take = (len - off) < rem ? (len - off) : rem;
        if (!strbuf_append(&p->env_payload, data + off, take)) {
            return STATUS_ERR_NOMEM;
        }
        off += take;

        if (p->env_payload.len == (size_t)p->env_expected_len) {
            const char *payload_str = p->env_payload.data ? p->env_payload.data : "";
            bool keep_going = true;
            if (on_frame) {
                keep_going = on_frame(frame_ctx, p->env_flags, payload_str, p->env_payload.len);
            }
            bool is_end = (p->env_flags == 2u);
            p->env_hdr_len = 0u;
            if (p->env_payload.cap > AGY_STREAM_SHRINK_THRESHOLD) {
                strbuf_free(&p->env_payload);
            } else {
                p->env_payload.len = 0u;
                if (p->env_payload.data) {
                    p->env_payload.data[0] = '\0';
                }
            }
            if (is_end) {
                p->end_stream_seen = true;
                if (out_stop) {
                    *out_stop = true;
                }
                return STATUS_OK;
            }
            if (!keep_going) {
                if (out_stop) {
                    *out_stop = true;
                }
                return STATUS_OK;
            }
        }
    }
    return STATUS_OK;
}

RelayStatus agy_stream_parser_feed(
    AgyConnectStreamParser *p,
    const uint8_t *data,
    size_t len,
    AgyStreamFrameFn on_frame,
    void *frame_ctx,
    bool *out_stop
) {
    if (!p || (!data && len > 0u)) {
        return STATUS_ERR_INVALID;
    }
    if (out_stop) {
        *out_stop = false;
    }
    if (p->proto_error) {
        return STATUS_ERR_PROTO;
    }
    if (!p->chunked) {
        return agy_feed_connect_bytes(p, data, len, on_frame, frame_ctx, out_stop);
    }

    size_t off = 0u;
    while (off < len) {
        if (p->chunk_state == 3) {
            if (out_stop) {
                *out_stop = true;
            }
            return STATUS_OK;
        }
        if (p->chunk_state == 0) {
            uint8_t b = data[off++];
            if (b == '\n') {
                if (p->chunk_line_overflow) {
                    p->proto_error = true;
                    return STATUS_ERR_PROTO;
                }
                if (p->chunk_line_len > 0u && p->chunk_line[p->chunk_line_len - 1u] == '\r') {
                    p->chunk_line_len--;
                }
                p->chunk_line[p->chunk_line_len] = '\0';
                size_t csz = 0u;
                if (!agy_parse_hex_chunk_size(p->chunk_line, p->chunk_line_len, &csz)) {
                    p->proto_error = true;
                    return STATUS_ERR_PROTO;
                }
                p->chunk_line_len = 0u;
                p->chunk_line_overflow = false;
                if (csz == 0u) {
                    p->chunk_state = 3;
                    if (out_stop) {
                        *out_stop = true;
                    }
                    return STATUS_OK;
                }
                p->chunk_rem = csz;
                p->chunk_state = 1;
            } else {
                if (p->chunk_line_len + 1u < sizeof(p->chunk_line)) {
                    p->chunk_line[p->chunk_line_len++] = (char)b;
                } else {
                    p->chunk_line_overflow = true;
                }
            }
        } else if (p->chunk_state == 1) {
            size_t avail = len - off;
            size_t take = avail < p->chunk_rem ? avail : p->chunk_rem;
            bool stop_now = false;
            RelayStatus st = agy_feed_connect_bytes(p, data + off, take, on_frame, frame_ctx, &stop_now);
            off += take;
            p->chunk_rem -= take;
            if (p->chunk_rem == 0u) {
                p->chunk_state = 2;
            }
            if (st != STATUS_OK) {
                return st;
            }
            if (stop_now) {
                if (out_stop) {
                    *out_stop = true;
                }
                return STATUS_OK;
            }
        } else if (p->chunk_state == 2) {
            uint8_t b = data[off++];
            if (b == '\n') {
                p->chunk_state = 0;
            } else if (b != '\r') {
                p->proto_error = true;
                return STATUS_ERR_PROTO;
            }
        }
    }
    return STATUS_OK;
}

/* --- Unary body chunked decoder --- */

typedef struct AgyUnaryChunkDecoder {
    int state; /* 0=size line, 1=payload, 2=trailing CRLF, 3=done */
    size_t rem;
    char line[64];
    size_t line_len;
    bool line_overflow;
    StrBuf *out;
} AgyUnaryChunkDecoder;

static RelayStatus agy_unary_chunk_feed(AgyUnaryChunkDecoder *d, const uint8_t *data, size_t len) {
    size_t off = 0u;
    while (off < len) {
        if (d->state == 3) {
            return STATUS_OK;
        }
        if (d->state == 0) {
            uint8_t b = data[off++];
            if (b == '\n') {
                if (d->line_overflow) {
                    return STATUS_ERR_PROTO;
                }
                if (d->line_len > 0u && d->line[d->line_len - 1u] == '\r') {
                    d->line_len--;
                }
                d->line[d->line_len] = '\0';
                size_t csz = 0u;
                if (!agy_parse_hex_chunk_size(d->line, d->line_len, &csz)) {
                    return STATUS_ERR_PROTO;
                }
                d->line_len = 0u;
                d->line_overflow = false;
                if (csz == 0u) {
                    d->state = 3;
                    return STATUS_OK;
                }
                if (csz > AGY_MAX_UNARY_BODY_BYTES - d->out->len) {
                    return STATUS_ERR_PROTO;
                }
                d->rem = csz;
                d->state = 1;
            } else {
                if (d->line_len + 1u < sizeof(d->line)) {
                    d->line[d->line_len++] = (char)b;
                } else {
                    d->line_overflow = true;
                }
            }
        } else if (d->state == 1) {
            size_t avail = len - off;
            size_t take = avail < d->rem ? avail : d->rem;
            if (take > AGY_MAX_UNARY_BODY_BYTES - d->out->len) {
                return STATUS_ERR_PROTO;
            }
            if (!strbuf_append(d->out, data + off, take)) {
                return STATUS_ERR_NOMEM;
            }
            off += take;
            d->rem -= take;
            if (d->rem == 0u) {
                d->state = 2;
            }
        } else if (d->state == 2) {
            uint8_t b = data[off++];
            if (b == '\n') {
                d->state = 0;
            } else if (b != '\r') {
                return STATUS_ERR_PROTO;
            }
        }
    }
    return STATUS_OK;
}

static void agy_extract_rpc_error(
    int http_status,
    const char *body,
    size_t body_len,
    const AgyDaemonInfo *daemon,
    char *err_buf,
    size_t err_cap
) {
    if (!err_buf || err_cap == 0u) {
        return;
    }
    err_buf[0] = '\0';
    if (body && body_len > 0u) {
        yyjson_doc *doc = yyjson_read(body, body_len, 0);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            const char *msg = yyjson_get_str(yyjson_obj_get(root, "message"));
            const char *code = yyjson_get_str(yyjson_obj_get(root, "code"));
            if (msg && msg[0] != '\0') {
                (void)snprintf(err_buf, err_cap, "%s", msg);
            } else if (code && code[0] != '\0') {
                (void)snprintf(err_buf, err_cap, "Antigravity RPC error: %s", code);
            }
            yyjson_doc_free(doc);
        }
    }
    if (err_buf[0] == '\0') {
        if (http_status == 401 || http_status == 403) {
            (void)snprintf(err_buf, err_cap, "Antigravity authentication rejected (HTTP %d)", http_status);
        } else if (http_status > 0) {
            (void)snprintf(err_buf, err_cap, "Antigravity RPC returned HTTP %d", http_status);
        } else {
            (void)snprintf(err_buf, err_cap, "Antigravity Hub language_server unavailable");
        }
    }
    if (daemon && daemon->csrf_token) {
        agy_redact_secret(err_buf, daemon->csrf_token, daemon->csrf_token_len);
    }
}

/* --- Unary Connect-RPC client --- */

void agy_rpc_response_free(AgyRpcResponse *resp) {
    if (!resp) {
        return;
    }
    free(resp->body);
    memset(resp, 0, sizeof(*resp));
}

RelayStatus agy_rpc_unary(
    const AgyDaemonInfo *daemon,
    const char *service,
    const char *method,
    const char *csrf_header,
    const char *req_json,
    size_t req_len,
    int timeout_ms,
    int wake_fd,
    const atomic_bool *stop_flag,
    AgyRpcResponse *out_resp
) {
    if (!out_resp) {
        return STATUS_ERR_INVALID;
    }
    memset(out_resp, 0, sizeof(*out_resp));

    if (!daemon || daemon->http_port == 0u || !daemon->csrf_token || daemon->csrf_token_len == 0u ||
        !service || !method || !csrf_header ||
        !agy_header_token_safe(service, strlen(service)) ||
        !agy_header_token_safe(method, strlen(method)) ||
        !agy_header_token_safe(csrf_header, strlen(csrf_header))) {
        out_resp->status = STATUS_ERR_INVALID;
        (void)snprintf(out_resp->err_msg, sizeof(out_resp->err_msg), "Invalid Antigravity RPC parameters");
        return STATUS_ERR_INVALID;
    }

    if (!req_json || req_len == 0u) {
        req_json = "{}";
        req_len = 2u;
    }
    if (timeout_ms <= 0) {
        timeout_ms = 10000;
    }

    uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
    int fd = agy_connect_loopback(daemon->http_port, timeout_ms, wake_fd, stop_flag);
    if (fd < 0) {
        out_resp->status = STATUS_ERR_IO;
        (void)snprintf(out_resp->err_msg, sizeof(out_resp->err_msg), "Antigravity Hub language_server unreachable");
        return STATUS_ERR_IO;
    }

    /* Build HTTP/1.1 POST request in heap buffer, wipe CSRF bytes immediately after send */
    size_t hdr_cap = 512u + strlen(service) + strlen(method) + strlen(csrf_header) + daemon->csrf_token_len;
    char *hdr = (char *)malloc(hdr_cap);
    if (!hdr) {
        close(fd);
        out_resp->status = STATUS_ERR_NOMEM;
        return STATUS_ERR_NOMEM;
    }
    int hn = snprintf(
        hdr, hdr_cap,
        "POST /%s/%s HTTP/1.1\r\n"
        "Host: 127.0.0.1:%u\r\n"
        "Content-Type: application/json\r\n"
        "Connect-Protocol-Version: 1\r\n"
        "Accept-Encoding: identity\r\n"
        "%s: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n",
        service, method,
        (unsigned)daemon->http_port,
        csrf_header, daemon->csrf_token,
        req_len
    );
    if (hn < 0 || (size_t)hn >= hdr_cap) {
        agy_secure_zero(hdr, hdr_cap);
        free(hdr);
        close(fd);
        out_resp->status = STATUS_ERR_INVALID;
        return STATUS_ERR_INVALID;
    }

    RelayStatus wst = agy_write_all(fd, (const uint8_t *)hdr, (size_t)hn, deadline, wake_fd, stop_flag);
    agy_secure_zero(hdr, hdr_cap);
    free(hdr);
    if (wst != STATUS_OK) {
        close(fd);
        out_resp->status = wst;
        (void)snprintf(out_resp->err_msg, sizeof(out_resp->err_msg), "Failed writing Antigravity RPC headers");
        return wst;
    }

    wst = agy_write_all(fd, (const uint8_t *)req_json, req_len, deadline, wake_fd, stop_flag);
    if (wst != STATUS_OK) {
        close(fd);
        out_resp->status = wst;
        (void)snprintf(out_resp->err_msg, sizeof(out_resp->err_msg), "Failed writing Antigravity RPC body");
        return wst;
    }

    AgyHttpRespHead head;
    StrBuf leftover;
    RelayStatus hst = agy_read_http_headers(fd, deadline, wake_fd, stop_flag, &head, &leftover);
    if (hst != STATUS_OK) {
        strbuf_free(&leftover);
        close(fd);
        out_resp->status = hst;
        (void)snprintf(out_resp->err_msg, sizeof(out_resp->err_msg),
                       hst == STATUS_ERR_TIMEOUT ? "Antigravity RPC timed out" : "Antigravity RPC read failed");
        return hst;
    }

    out_resp->http_status = head.status;
    StrBuf body;
    strbuf_init(&body);

    RelayStatus bst = STATUS_OK;
    if (head.chunked) {
        AgyUnaryChunkDecoder dec;
        memset(&dec, 0, sizeof(dec));
        dec.out = &body;
        if (leftover.len > 0u) {
            bst = agy_unary_chunk_feed(&dec, (const uint8_t *)leftover.data, leftover.len);
        }
        uint8_t tmp[8192];
        while (bst == STATUS_OK && dec.state != 3) {
            ssize_t n = agy_read_some(fd, tmp, sizeof(tmp), true, deadline, wake_fd, stop_flag);
            if (n == -2) {
                bst = agy_stop_requested(stop_flag) ? STATUS_ERR_IO : STATUS_ERR_TIMEOUT;
                break;
            }
            if (n <= 0) {
                bst = STATUS_ERR_IO;
                break;
            }
            bst = agy_unary_chunk_feed(&dec, tmp, (size_t)n);
        }
    } else if (head.has_content_length) {
        if (head.content_length > AGY_MAX_UNARY_BODY_BYTES) {
            bst = STATUS_ERR_PROTO;
        } else {
            if (leftover.len > 0u) {
                size_t take = leftover.len < head.content_length ? leftover.len : head.content_length;
                if (!strbuf_append(&body, leftover.data, take)) {
                    bst = STATUS_ERR_NOMEM;
                }
            }
            uint8_t tmp[8192];
            while (bst == STATUS_OK && body.len < head.content_length) {
                size_t need = head.content_length - body.len;
                size_t cap = need < sizeof(tmp) ? need : sizeof(tmp);
                ssize_t n = agy_read_some(fd, tmp, cap, true, deadline, wake_fd, stop_flag);
                if (n == -2) {
                    bst = agy_stop_requested(stop_flag) ? STATUS_ERR_IO : STATUS_ERR_TIMEOUT;
                    break;
                }
                if (n <= 0) {
                    bst = STATUS_ERR_IO;
                    break;
                }
                if (!strbuf_append(&body, tmp, (size_t)n)) {
                    bst = STATUS_ERR_NOMEM;
                    break;
                }
            }
        }
    } else {
        if (leftover.len > AGY_MAX_UNARY_BODY_BYTES) {
            bst = STATUS_ERR_PROTO;
        } else if (leftover.len > 0u && !strbuf_append(&body, leftover.data, leftover.len)) {
            bst = STATUS_ERR_NOMEM;
        }
        uint8_t tmp[8192];
        while (bst == STATUS_OK) {
            ssize_t n = agy_read_some(fd, tmp, sizeof(tmp), true, deadline, wake_fd, stop_flag);
            if (n == 0) {
                break;
            }
            if (n == -2) {
                bst = agy_stop_requested(stop_flag) ? STATUS_ERR_IO : STATUS_ERR_TIMEOUT;
                break;
            }
            if (n < 0) {
                bst = STATUS_ERR_IO;
                break;
            }
            if ((size_t)n > AGY_MAX_UNARY_BODY_BYTES - body.len) {
                bst = STATUS_ERR_PROTO;
                break;
            }
            if (!strbuf_append(&body, tmp, (size_t)n)) {
                bst = STATUS_ERR_NOMEM;
                break;
            }
        }
    }

    strbuf_free(&leftover);
    close(fd);

    if (bst != STATUS_OK) {
        strbuf_free(&body);
        out_resp->status = bst;
        agy_extract_rpc_error(head.status, NULL, 0u, daemon, out_resp->err_msg, sizeof(out_resp->err_msg));
        return bst;
    }

    /* Guarantee NUL-terminated body buffer */
    if (!body.data) {
        body.data = (char *)calloc(1u, 1u);
        body.len = 0u;
    }
    out_resp->body = body.data;
    out_resp->body_len = body.len;

    if (head.status == 401 || head.status == 403) {
        out_resp->status = STATUS_ERR_AUTH;
        agy_extract_rpc_error(head.status, out_resp->body, out_resp->body_len, daemon,
                              out_resp->err_msg, sizeof(out_resp->err_msg));
        return STATUS_ERR_AUTH;
    }
    if (head.status == 404) {
        out_resp->status = STATUS_ERR_NOT_FOUND;
        agy_extract_rpc_error(head.status, out_resp->body, out_resp->body_len, daemon,
                              out_resp->err_msg, sizeof(out_resp->err_msg));
        return STATUS_ERR_NOT_FOUND;
    }
    if (head.status < 200 || head.status >= 300) {
        out_resp->status = STATUS_ERR_PROTO;
        agy_extract_rpc_error(head.status, out_resp->body, out_resp->body_len, daemon,
                              out_resp->err_msg, sizeof(out_resp->err_msg));
        return STATUS_ERR_PROTO;
    }

    out_resp->status = STATUS_OK;
    return STATUS_OK;
}

/* --- Streaming Connect-RPC client (application/connect+json) --- */

RelayStatus agy_rpc_stream(
    const AgyDaemonInfo *daemon,
    const char *service,
    const char *method,
    const char *csrf_header,
    const char *req_json,
    size_t req_len,
    int connect_timeout_ms,
    int wake_fd,
    const atomic_bool *stop_flag,
    AgyStreamFrameFn on_frame,
    void *frame_ctx,
    int *out_http_status,
    char *err_buf,
    size_t err_cap
) {
    if (out_http_status) {
        *out_http_status = 0;
    }
    if (err_buf && err_cap > 0u) {
        err_buf[0] = '\0';
    }

    if (!daemon || daemon->http_port == 0u || !daemon->csrf_token || daemon->csrf_token_len == 0u ||
        !service || !method || !csrf_header ||
        !agy_header_token_safe(service, strlen(service)) ||
        !agy_header_token_safe(method, strlen(method)) ||
        !agy_header_token_safe(csrf_header, strlen(csrf_header)) ||
        req_len > AGY_MAX_STREAM_FRAME_BYTES) {
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "Invalid Antigravity stream parameters");
        }
        return STATUS_ERR_INVALID;
    }

    if (!req_json || req_len == 0u) {
        req_json = "{}";
        req_len = 2u;
    }
    if (connect_timeout_ms <= 0) {
        connect_timeout_ms = 5000;
    }

    uint64_t hdr_deadline = monotonic_ms() + (uint64_t)(connect_timeout_ms < 10000 ? 10000 : connect_timeout_ms);
    int fd = agy_connect_loopback(daemon->http_port, connect_timeout_ms, wake_fd, stop_flag);
    if (fd < 0) {
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "Antigravity Hub language_server unreachable");
        }
        return STATUS_ERR_IO;
    }

    size_t env_len = 5u + req_len;
    size_t hdr_cap = 600u + strlen(service) + strlen(method) + strlen(csrf_header) + daemon->csrf_token_len;
    char *hdr = (char *)malloc(hdr_cap);
    if (!hdr) {
        close(fd);
        return STATUS_ERR_NOMEM;
    }
    int hn = snprintf(
        hdr, hdr_cap,
        "POST /%s/%s HTTP/1.1\r\n"
        "Host: 127.0.0.1:%u\r\n"
        "Content-Type: application/connect+json\r\n"
        "Connect-Protocol-Version: 1\r\n"
        "Accept-Encoding: identity\r\n"
        "Connect-Accept-Encoding: identity\r\n"
        "%s: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n",
        service, method,
        (unsigned)daemon->http_port,
        csrf_header, daemon->csrf_token,
        env_len
    );
    if (hn < 0 || (size_t)hn >= hdr_cap) {
        agy_secure_zero(hdr, hdr_cap);
        free(hdr);
        close(fd);
        return STATUS_ERR_INVALID;
    }

    RelayStatus wst = agy_write_all(fd, (const uint8_t *)hdr, (size_t)hn, hdr_deadline, wake_fd, stop_flag);
    agy_secure_zero(hdr, hdr_cap);
    free(hdr);
    if (wst != STATUS_OK) {
        close(fd);
        return wst;
    }

    uint8_t env_hdr[5];
    env_hdr[0] = 0u;
    env_hdr[1] = (uint8_t)((req_len >> 24) & 0xffu);
    env_hdr[2] = (uint8_t)((req_len >> 16) & 0xffu);
    env_hdr[3] = (uint8_t)((req_len >> 8) & 0xffu);
    env_hdr[4] = (uint8_t)(req_len & 0xffu);

    wst = agy_write_all(fd, env_hdr, 5u, hdr_deadline, wake_fd, stop_flag);
    if (wst == STATUS_OK) {
        wst = agy_write_all(fd, (const uint8_t *)req_json, req_len, hdr_deadline, wake_fd, stop_flag);
    }
    if (wst != STATUS_OK) {
        close(fd);
        return wst;
    }

    AgyHttpRespHead head;
    StrBuf leftover;
    RelayStatus hst = agy_read_http_headers(fd, hdr_deadline, wake_fd, stop_flag, &head, &leftover);
    if (hst != STATUS_OK) {
        strbuf_free(&leftover);
        close(fd);
        return hst;
    }
    if (out_http_status) {
        *out_http_status = head.status;
    }

    if (head.status == 401 || head.status == 403) {
        agy_extract_rpc_error(head.status, leftover.data, leftover.len, daemon, err_buf, err_cap);
        strbuf_free(&leftover);
        close(fd);
        return STATUS_ERR_AUTH;
    }
    if (head.status < 200 || head.status >= 300) {
        agy_extract_rpc_error(head.status, leftover.data, leftover.len, daemon, err_buf, err_cap);
        strbuf_free(&leftover);
        close(fd);
        return STATUS_ERR_PROTO;
    }

    AgyConnectStreamParser parser;
    agy_stream_parser_init(&parser, head.chunked);

    bool stop_now = false;
    RelayStatus st = STATUS_OK;
    if (leftover.len > 0u) {
        st = agy_stream_parser_feed(&parser, (const uint8_t *)leftover.data, leftover.len,
                                       on_frame, frame_ctx, &stop_now);
    }
    strbuf_free(&leftover);

    uint8_t *tmp = (uint8_t *)malloc(65536u);
    if (!tmp) {
        agy_stream_parser_free(&parser);
        close(fd);
        return STATUS_ERR_NOMEM;
    }
    while (st == STATUS_OK && !stop_now) {
        ssize_t n = agy_read_some(fd, tmp, 65536u, false, 0u, wake_fd, stop_flag);
        if (n == -3) {
            if (on_frame && !on_frame(frame_ctx, AGY_FRAME_IDLE_TICK, NULL, 0u)) {
                stop_now = true;
            }
            continue;
        }
        if (n == 0) {
            /* EOF before clean end-of-stream */
            st = parser.end_stream_seen ? STATUS_OK : STATUS_ERR_IO;
            break;
        }
        if (n == -2) {
            /* Cancelled cleanly via wake_fd or stop_flag */
            st = STATUS_OK;
            break;
        }
        if (n < 0) {
            st = STATUS_ERR_IO;
            break;
        }
        st = agy_stream_parser_feed(&parser, tmp, (size_t)n, on_frame, frame_ctx, &stop_now);
    }

    free(tmp);
    agy_stream_parser_free(&parser);
    close(fd);
    return st;
}

/* --- SendUserCascadeMessage payload builder --- */

#define AGY_MAX_MEDIA_TOTAL_BYTES (48u * 1024u * 1024u)

static bool agy_mem_contains(const uint8_t *haystack, size_t hlen, const uint8_t *needle, size_t nlen) {
    if (!haystack || !needle || nlen == 0u || hlen < nlen) {
        return false;
    }
    for (size_t i = 0u; i + nlen <= hlen; i++) {
        if (memcmp(haystack + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static const char *agy_detect_image_mime(const uint8_t *buf, size_t len) {
    if (!buf || len < 3u) {
        return NULL;
    }
    if (len >= 8u && memcmp(buf, "\x89PNG\r\n\x1a\n", 8u) == 0) {
        return "image/png";
    }
    if (buf[0] == 0xffu && buf[1] == 0xd8u && buf[2] == 0xffu) {
        return "image/jpeg";
    }
    if (len >= 12u && memcmp(buf, "RIFF", 4u) == 0 && memcmp(buf + 8, "WEBP", 4u) == 0) {
        return "image/webp";
    }
    if (len >= 6u && (memcmp(buf, "GIF87a", 6u) == 0 || memcmp(buf, "GIF89a", 6u) == 0)) {
        return "image/gif";
    }
    return NULL;
}

static const char *agy_detect_audio_or_container_mime(const char *path, const uint8_t *buf, size_t len) {
    if (!buf || len < 3u) {
        return NULL;
    }
    if (len >= 12u && memcmp(buf, "RIFF", 4u) == 0 && memcmp(buf + 8, "WAVE", 4u) == 0) {
        return "audio/wav";
    }
    if (len >= 12u && memcmp(buf, "FORM", 4u) == 0 && memcmp(buf + 8, "AIFF", 4u) == 0) {
        return "audio/aiff";
    }
    if (memcmp(buf, "ID3", 3u) == 0) {
        return "audio/mpeg";
    }
    if (len >= 4u && memcmp(buf, "OggS", 4u) == 0) {
        static const uint8_t opus_tag[8] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd'};
        static const uint8_t vorbis_tag[7] = {0x01, 'v', 'o', 'r', 'b', 'i', 's'};
        size_t probe = len < 512u ? len : 512u;
        if (agy_mem_contains(buf, probe, opus_tag, sizeof(opus_tag)) ||
            agy_mem_contains(buf, probe, vorbis_tag, sizeof(vorbis_tag))) {
            return "audio/ogg";
        }
    }
    if (len >= 4u && memcmp(buf, "fLaC", 4u) == 0) {
        return "audio/flac";
    }
    if (len >= 5u && memcmp(buf, "%PDF-", 5u) == 0) {
        return "application/pdf";
    }
    if (len >= 12u && memcmp(buf + 4, "ftyp", 4u) == 0) {
        const char *dot = path ? strrchr(path, '.') : NULL;
        if (dot) {
            if (strcasecmp(dot, ".mov") == 0) {
                return "video/quicktime";
            }
            if (strcasecmp(dot, ".mp4") == 0) {
                return "video/mp4";
            }
            if (strcasecmp(dot, ".m4a") == 0) {
                return "audio/mp4";
            }
        }
        if (memcmp(buf + 8, "M4A ", 4u) == 0 || memcmp(buf + 8, "M4B ", 4u) == 0) {
            return "audio/mp4";
        }
        if (memcmp(buf + 8, "qt  ", 4u) == 0) {
            return "video/quicktime";
        }
        return "video/mp4";
    }
    if (len >= 4u && buf[0] == 0xffu) {
        if ((buf[1] & 0xf6u) == 0xf0u) {
            return "audio/aac";
        }
        if ((buf[1] & 0xe0u) == 0xe0u && (buf[1] & 0x06u) != 0u &&
            (buf[2] & 0xf0u) != 0xf0u && (buf[2] & 0xf0u) != 0u &&
            (buf[2] & 0x0cu) != 0x0cu) {
            return "audio/mpeg";
        }
    }
    return NULL;
}

static const char *agy_mime_from_extension(const char *path) {
    if (!path) {
        return NULL;
    }
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    if (!dot || dot[1] == '\0') {
        return NULL;
    }
    char ext[24];
    size_t i = 0u;
    for (; dot[i] != '\0' && i + 1u < sizeof(ext); i++) {
        ext[i] = (char)tolower((unsigned char)dot[i]);
    }
    ext[i] = '\0';

    static const struct {
        const char *ext;
        const char *mime;
    } kExtMimes[] = {
        {".txt", "text/plain"},
        {".md", "text/markdown"},
        {".csv", "text/csv"},
        {".json", "application/json"},
        {".xml", "application/xml"},
        {".html", "text/html"},
        {".htm", "text/html"},
        {".pdf", "application/pdf"},
        {".docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {".xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
        {".pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
        {".mp3", "audio/mpeg"},
        {".wav", "audio/wav"},
        {".m4a", "audio/mp4"},
        {".ogg", "audio/ogg"},
        {".flac", "audio/flac"},
        {".aac", "audio/aac"},
        {".mp4", "video/mp4"},
        {".webm", "video/webm"},
        {".mov", "video/quicktime"},
        {".c", "text/plain"},
        {".h", "text/plain"},
        {".py", "text/plain"},
        {".js", "text/plain"},
        {".ts", "text/plain"},
        {".yaml", "text/plain"},
        {".yml", "text/plain"},
        {".sh", "text/plain"},
        {".sql", "text/plain"},
        {".log", "text/plain"},
        {".png", "image/png"},
        {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"},
        {".webp", "image/webp"},
        {".gif", "image/gif"}
    };
    for (size_t k = 0u; k < sizeof(kExtMimes) / sizeof(kExtMimes[0]); k++) {
        if (strcmp(ext, kExtMimes[k].ext) == 0) {
            return kExtMimes[k].mime;
        }
    }
    return NULL;
}

static bool agy_is_utf8_plain_text(const uint8_t *buf, size_t len) {
    if (!buf || len == 0u) {
        return false;
    }
    size_t limit = len < 65536u ? len : 65536u;
    bool truncated = (limit < len);
    size_t i = 0u;
    while (i < limit) {
        uint8_t c = buf[i];
        if (c == 0x00u || c == 0x7fu) {
            return false;
        }
        if (c < 0x20u) {
            if (c != '\t' && c != '\n' && c != '\r' && c != '\f' && c != '\b') {
                return false;
            }
            i++;
            continue;
        }
        if (c < 0x80u) {
            i++;
            continue;
        }
        size_t need = 0u;
        uint32_t cp = 0u;
        if ((c & 0xe0u) == 0xc0u) {
            need = 2u;
            cp = c & 0x1fu;
        } else if ((c & 0xf0u) == 0xe0u) {
            need = 3u;
            cp = c & 0x0fu;
        } else if ((c & 0xf8u) == 0xf0u) {
            need = 4u;
            cp = c & 0x07u;
        } else {
            return false;
        }
        if (i + need > limit) {
            return truncated;
        }
        for (size_t k = 1u; k < need; k++) {
            uint8_t cc = buf[i + k];
            if ((cc & 0xc0u) != 0x80u) {
                return false;
            }
            cp = (cp << 6) | (cc & 0x3fu);
        }
        if ((need == 2u && cp < 0x80u) ||
            (need == 3u && (cp < 0x800u || (cp >= 0xd800u && cp <= 0xdfffu))) ||
            (need == 4u && (cp < 0x10000u || cp > 0x10ffffu))) {
            return false;
        }
        i += need;
    }
    return true;
}

static const char *agy_detect_attachment_mime(const char *path, const uint8_t *buf, size_t len) {
    const char *m = agy_detect_image_mime(buf, len);
    if (m) {
        return m;
    }
    m = agy_detect_audio_or_container_mime(path, buf, len);
    if (m) {
        return m;
    }
    m = agy_mime_from_extension(path);
    if (m) {
        return m;
    }
    if (agy_is_utf8_plain_text(buf, len)) {
        return "text/plain";
    }
    return NULL;
}

static bool agy_is_abs_path(const char *path) {
    if (!path || path[0] == '\0') {
        return false;
    }
    if (path[0] == '/') {
        return true;
    }
#ifdef _WIN32
    if (isalpha((unsigned char)path[0]) && path[1] == ':' &&
        (path[2] == '/' || path[2] == '\\')) {
        return true;
    }
#endif
    return false;
}

static const char *agy_clean_upload_name(const char *path) {
    if (!path) {
        return "";
    }
    const char *slash = strrchr(path, '/');
#ifdef _WIN32
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) {
        slash = bslash;
    }
#endif
    const char *base = slash ? slash + 1 : path;
    if (strlen(base) > 37u && base[36] == '-') {
        return base + 37;
    }
    return base;
}

static bool agy_path_to_file_uri(const char *path, char *out, size_t out_cap) {
    if (!agy_is_abs_path(path) || !out || out_cap < 12u) {
        return false;
    }
    static const char kHex[] = "0123456789ABCDEF";
    size_t pos = 0u;
    memcpy(out, "file://", 7u);
    pos = 7u;
#ifdef _WIN32
    if (path[0] != '/') {
        out[pos++] = '/';
    }
#endif
    for (size_t idx = 0u; path[idx] != '\0'; idx++) {
        unsigned char c = (unsigned char)path[idx];
#ifdef _WIN32
        if (c == '\\') {
            c = '/';
        }
        bool is_drive_colon = (idx == 1u && c == ':' && isalpha((unsigned char)path[0]));
#else
        bool is_drive_colon = false;
#endif
        bool safe = (c >= 'A' && c <= 'Z') ||
                    (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') ||
                    c == '-' || c == '_' || c == '.' || c == '~' || c == '/' ||
                    is_drive_colon;
        if (safe) {
            if (pos + 2u > out_cap) {
                return false;
            }
            out[pos++] = (char)c;
        } else {
            if (pos + 4u > out_cap) {
                return false;
            }
            out[pos++] = '%';
            out[pos++] = kHex[(c >> 4) & 0x0fu];
            out[pos++] = kHex[c & 0x0fu];
        }
    }
    out[pos] = '\0';
    return true;
}

static bool agy_valid_upload_file_max(const char *home_dir, const char *path, size_t max_bytes) {
    if (!home_dir || !agy_is_abs_path(path)) {
        return false;
    }
    if (strstr(path, "/../") != NULL
#ifdef _WIN32
        || strstr(path, "\\..\\") != NULL || strstr(path, "\\../") != NULL ||
        strstr(path, "/..\\") != NULL
#endif
    ) {
        return false;
    }
    size_t plen = strlen(path);
    if (plen >= 3u && (strcmp(path + plen - 3u, "/..") == 0
#ifdef _WIN32
                       || strcmp(path + plen - 3u, "\\..") == 0
#endif
    )) {
        return false;
    }
    char upload_dir[PATH_MAX];
    int dn = snprintf(upload_dir, sizeof(upload_dir), "%s/.fastcontrol/uploads/", home_dir);
    if (dn < 0 || (size_t)dn >= sizeof(upload_dir)) {
        return false;
    }
#ifdef _WIN32
    if (plen <= (size_t)dn) {
        return false;
    }
    for (size_t i = 0u; i < (size_t)dn; i++) {
        char ca = (path[i] == '\\') ? '/' : (char)tolower((unsigned char)path[i]);
        char cb = (upload_dir[i] == '\\') ? '/' : (char)tolower((unsigned char)upload_dir[i]);
        if (ca != cb) {
            return false;
        }
    }
#else
    if (strncmp(path, upload_dir, (size_t)dn) != 0) {
        return false;
    }
#endif
    const char *base = path + dn;
    if (base[0] == '\0' || base[0] == '.' || strchr(base, '/') != NULL
#ifdef _WIN32
        || strchr(base, '\\') != NULL
#endif
    ) {
        return false;
    }
    struct stat st;
    return lstat(path, &st) == 0 && S_ISREG(st.st_mode) &&
           st.st_size > 0 && (uint64_t)st.st_size <= (uint64_t)max_bytes;
}

static bool agy_valid_upload_file(const char *home_dir, const char *path) {
    return agy_valid_upload_file_max(home_dir, path, MAX_UPLOAD_BYTES);
}

static bool agy_append_media_entry(
    yyjson_mut_doc *doc,
    yyjson_mut_val *media_arr,
    const char *mime_type,
    const uint8_t *raw,
    size_t raw_len,
    const char *display_name
) {
    if (!doc || !media_arr || !mime_type || mime_type[0] == '\0' ||
        !raw || raw_len == 0u || raw_len > (size_t)INT_MAX / 2u) {
        return false;
    }
    size_t b64_cap = ((raw_len + 2u) / 3u) * 4u + 1u;
    unsigned char *b64 = (unsigned char *)malloc(b64_cap);
    if (!b64) {
        return false;
    }
    int b64_len = EVP_EncodeBlock(b64, raw, (int)raw_len);
    if (b64_len <= 0) {
        free(b64);
        return false;
    }
    /* exa.codeium_common_pb.Media uses inlineData (never data or uri on send). */
    yyjson_mut_val *m = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, m, "mimeType", mime_type);
    yyjson_mut_obj_add_strncpy(doc, m, "inlineData", (const char *)b64, (size_t)b64_len);
    if (display_name && display_name[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, m, "displayName", display_name);
        yyjson_mut_obj_add_strcpy(doc, m, "description", display_name);
    }
    yyjson_mut_arr_add_val(media_arr, m);
    free(b64);
    return true;
}

char *agy_build_send_payload(
    const char *cascade_id,
    const char *text,
    const char *const *image_paths,
    size_t image_count,
    const char *const *file_paths,
    size_t file_count,
    const char *home_dir,
    const char *requested_model,
    const char *permission_mode,
    size_t *out_len
) {
    if (out_len) {
        *out_len = 0u;
    }
    if (!cascade_id || cascade_id[0] == '\0') {
        return NULL;
    }
    if (image_count > 0u && (!image_paths || !home_dir || home_dir[0] == '\0')) {
        return NULL;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return NULL;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    yyjson_mut_obj_add_strcpy(doc, root, "cascadeId", cascade_id);

    yyjson_mut_val *items = yyjson_mut_arr(doc);
    if (text && text[0] != '\0') {
        yyjson_mut_val *item = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, item, "text", text);
        yyjson_mut_arr_add_val(items, item);
    }

    yyjson_mut_val *media_arr = yyjson_mut_arr(doc);
    size_t media_added = 0u;
    size_t total_media_bytes = 0u;

    /* Fail loudly if any requested image is missing, outside uploads, unreadable, or exceeds limit. */
    if (image_count > 0u) {
        for (size_t i = 0u; i < image_count && i < 12u; i++) {
            const char *ipath = image_paths[i];
            if (!agy_valid_upload_file(home_dir, ipath)) {
                yyjson_mut_doc_free(doc);
                return NULL;
            }
            uint8_t *raw = NULL;
            size_t raw_len = 0u;
            if (!read_file_bounded(ipath, MAX_UPLOAD_BYTES, &raw, &raw_len) ||
                !raw || raw_len == 0u) {
                free(raw);
                yyjson_mut_doc_free(doc);
                return NULL;
            }
            if (raw_len > AGY_MAX_MEDIA_TOTAL_BYTES - total_media_bytes) {
                free(raw);
                yyjson_mut_doc_free(doc);
                return NULL;
            }
            const char *mime = agy_detect_image_mime(raw, raw_len);
            if (!mime) {
                mime = agy_mime_from_extension(ipath);
            }
            if (!mime) {
                mime = "application/octet-stream";
            }
            const char *dname = agy_clean_upload_name(ipath);
            bool ok = agy_append_media_entry(doc, media_arr, mime, raw, raw_len, dname);
            free(raw);
            if (!ok) {
                yyjson_mut_doc_free(doc);
                return NULL;
            }
            total_media_bytes += raw_len;
            media_added++;
        }
    }

    /* Non-image uploaded files: emit ContextScopeItem file URI + inline Media when supported. */
    if (file_paths && file_count > 0u && home_dir && home_dir[0] != '\0') {
        for (size_t i = 0u; i < file_count && i < 12u; i++) {
            const char *fpath = file_paths[i];
            if (!agy_valid_upload_file_max(home_dir, fpath, AGY_MAX_MEDIA_TOTAL_BYTES)) {
                continue;
            }
            char file_uri[PATH_MAX * 3];
            if (agy_path_to_file_uri(fpath, file_uri, sizeof(file_uri))) {
                yyjson_mut_val *scope_wrap = yyjson_mut_obj(doc);
                yyjson_mut_val *scope_item = yyjson_mut_obj(doc);
                yyjson_mut_val *file_obj = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, file_obj, "absoluteUri", file_uri);
                yyjson_mut_obj_add_val(doc, scope_item, "file", file_obj);
                yyjson_mut_obj_add_val(doc, scope_wrap, "item", scope_item);
                yyjson_mut_arr_add_val(items, scope_wrap);
            }

            uint8_t *raw = NULL;
            size_t raw_len = 0u;
            if (!read_file_bounded(fpath, AGY_MAX_MEDIA_TOTAL_BYTES, &raw, &raw_len) ||
                !raw || raw_len == 0u) {
                free(raw);
                continue;
            }
            if (raw_len <= AGY_MAX_MEDIA_TOTAL_BYTES - total_media_bytes) {
                const char *mime = agy_detect_attachment_mime(fpath, raw, raw_len);
                if (mime) {
                    const char *dname = agy_clean_upload_name(fpath);
                    if (agy_append_media_entry(doc, media_arr, mime, raw, raw_len, dname)) {
                        total_media_bytes += raw_len;
                        media_added++;
                    }
                }
            }
            free(raw);
        }
    }

    yyjson_mut_obj_add_val(doc, root, "items", items);
    if (media_added > 0u) {
        yyjson_mut_obj_add_val(doc, root, "media", media_arr);
    }
    yyjson_mut_obj_add_bool(doc, root, "blocking", false);
    yyjson_mut_obj_add_str(doc, root, "deliveryStrategy", "MESSAGE_DELIVERY_STRATEGY_NEXT_INVOCATION");

    bool has_model = (requested_model && requested_model[0] != '\0');
    const char *auto_exec_policy = NULL;
    bool set_apply_edits = false;
    bool apply_edits_val = false;
    bool set_plan_readonly = false;
    if (permission_mode && permission_mode[0] != '\0') {
        if (strcmp(permission_mode, "full-access") == 0 ||
            strcmp(permission_mode, "bypassPermissions") == 0) {
            auto_exec_policy = "CASCADE_COMMANDS_AUTO_EXECUTION_EAGER";
            set_apply_edits = true;
            apply_edits_val = true;
        } else if (strcmp(permission_mode, "auto") == 0) {
            auto_exec_policy = "CASCADE_COMMANDS_AUTO_EXECUTION_AUTO";
            set_apply_edits = true;
            apply_edits_val = true;
        } else if (strcmp(permission_mode, "accept-edits") == 0 ||
                   strcmp(permission_mode, "acceptEdits") == 0) {
            auto_exec_policy = "CASCADE_COMMANDS_AUTO_EXECUTION_OFF";
            set_apply_edits = true;
            apply_edits_val = true;
        } else if (strcmp(permission_mode, "plan") == 0) {
            auto_exec_policy = "CASCADE_COMMANDS_AUTO_EXECUTION_OFF";
            set_apply_edits = true;
            apply_edits_val = false;
            set_plan_readonly = true;
        } else if (strcmp(permission_mode, "default") == 0) {
            auto_exec_policy = "CASCADE_COMMANDS_AUTO_EXECUTION_OFF";
            set_apply_edits = true;
            apply_edits_val = false;
        }
    }

    if (has_model || auto_exec_policy != NULL || set_apply_edits || set_plan_readonly) {
        yyjson_mut_val *cfg = yyjson_mut_obj(doc);
        yyjson_mut_val *pcfg = yyjson_mut_obj(doc);
        if (has_model) {
            yyjson_mut_val *rm = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_strcpy(doc, rm, "model", requested_model);
            yyjson_mut_obj_add_val(doc, pcfg, "requestedModel", rm);
        }
        if (set_plan_readonly) {
            yyjson_mut_val *conv = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, conv, "plannerMode", "CONVERSATIONAL_PLANNER_MODE_READ_ONLY");
            yyjson_mut_obj_add_val(doc, pcfg, "conversational", conv);
        }
        if (auto_exec_policy != NULL || set_apply_edits) {
            yyjson_mut_val *tcfg = yyjson_mut_obj(doc);
            if (auto_exec_policy != NULL) {
                yyjson_mut_val *rc = yyjson_mut_obj(doc);
                yyjson_mut_val *acc = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_str(doc, acc, "autoExecutionPolicy", auto_exec_policy);
                yyjson_mut_obj_add_val(doc, rc, "autoCommandConfig", acc);
                yyjson_mut_obj_add_val(doc, tcfg, "runCommand", rc);
            }
            if (set_apply_edits) {
                yyjson_mut_val *code_cfg = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_bool(doc, code_cfg, "applyEdits", apply_edits_val);
                yyjson_mut_obj_add_val(doc, tcfg, "code", code_cfg);
            }
            yyjson_mut_obj_add_val(doc, pcfg, "toolConfig", tcfg);
        }
        yyjson_mut_obj_add_val(doc, cfg, "plannerConfig", pcfg);
        yyjson_mut_obj_add_val(doc, root, "cascadeConfig", cfg);
    }

    char *json = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    return json;
}

/* --- Offline detection & Antigravity CLI (agy) discovery --- */

static bool agy_is_regular_file(const char *path) {
    if (!path || path[0] == '\0') {
        return false;
    }
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool agy_is_executable_file(const char *path) {
    if (!path || path[0] == '\0') {
        return false;
    }
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

static bool agy_search_path_for(const char *name, char *out_path, size_t out_cap) {
    if (!name || name[0] == '\0' || !out_path || out_cap == 0u) {
        return false;
    }
    const char *path_env = getenv("PATH");
    if (!path_env || path_env[0] == '\0') {
        return false;
    }
    const char *p = path_env;
#ifdef _WIN32
    static const char *const kExts[] = { "", ".exe", ".cmd", ".bat" };
    while (*p != '\0') {
        const char *sep = strchr(p, ';');
        size_t dlen = sep ? (size_t)(sep - p) : strlen(p);
        while (dlen > 0u && (p[dlen - 1u] == '\\' || p[dlen - 1u] == '/')) {
            dlen--;
        }
        if (dlen > 0u && dlen < PATH_MAX - 16u) {
            for (size_t ei = 0u; ei < sizeof(kExts) / sizeof(kExts[0]); ei++) {
                char cand[PATH_MAX];
                int n = snprintf(cand, sizeof(cand), "%.*s\\%s%s", (int)dlen, p, name, kExts[ei]);
                if (n > 0 && (size_t)n < sizeof(cand) && agy_is_executable_file(cand)) {
                    (void)snprintf(out_path, out_cap, "%s", cand);
                    return true;
                }
            }
        }
        if (!sep) {
            break;
        }
        p = sep + 1;
    }
#else
    while (*p != '\0') {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        if (dlen > 0u && dlen < PATH_MAX - 2u) {
            char cand[PATH_MAX];
            int n = snprintf(cand, sizeof(cand), "%.*s/%s", (int)dlen, p, name);
            if (n > 0 && (size_t)n < sizeof(cand) && agy_is_executable_file(cand)) {
                (void)snprintf(out_path, out_cap, "%s", cand);
                return true;
            }
        }
        if (!colon) {
            break;
        }
        p = colon + 1;
    }
#endif
    return false;
}

bool agy_has_summaries_db(const char *home_dir) {
    if (!home_dir || home_dir[0] == '\0') {
        return false;
    }
    static const char *const kDirs[2] = { "antigravity", "antigravity-cli" };
    for (size_t i = 0u; i < 2u; i++) {
        char db_path[PATH_MAX];
        int n = snprintf(db_path, sizeof(db_path), "%s/.gemini/%s/conversation_summaries.db",
                         home_dir, kDirs[i]);
        if (n > 0 && (size_t)n < sizeof(db_path) && agy_is_regular_file(db_path)) {
            return true;
        }
    }
    return false;
}

bool agy_find_cli_binary(const char *home_dir, char *out_path, size_t out_cap) {
    if (!out_path || out_cap == 0u) {
        return false;
    }
    out_path[0] = '\0';

    /* 1. Explicit environment overrides take highest priority */
    static const char *const kEnvVars[2] = { "AGY_BIN", "ANTIGRAVITY_CLI" };
    for (size_t i = 0u; i < 2u; i++) {
        const char *val = getenv(kEnvVars[i]);
        if (!val || val[0] == '\0') {
            continue;
        }
        if (strchr(val, '/') != NULL
#ifdef _WIN32
            || strchr(val, '\\') != NULL
#endif
        ) {
            if (agy_is_executable_file(val)) {
                (void)snprintf(out_path, out_cap, "%s", val);
                return true;
            }
        } else if (agy_search_path_for(val, out_path, out_cap)) {
            return true;
        }
    }

    /* 2. Process PATH lookup */
    if (agy_search_path_for("agy", out_path, out_cap)) {
        return true;
    }

    /* 3. User-scoped and standard macOS/POSIX install paths */
    if (home_dir && home_dir[0] != '\0') {
        char cand[PATH_MAX];
        int n = snprintf(cand, sizeof(cand), "%s/.local/bin/agy", home_dir);
        if (n > 0 && (size_t)n < sizeof(cand) && agy_is_executable_file(cand)) {
            (void)snprintf(out_path, out_cap, "%s", cand);
            return true;
        }
        n = snprintf(cand, sizeof(cand), "%s/.antigravity/bin/agy", home_dir);
        if (n > 0 && (size_t)n < sizeof(cand) && agy_is_executable_file(cand)) {
            (void)snprintf(out_path, out_cap, "%s", cand);
            return true;
        }
    }

    static const char *const kStdPaths[] = {
        "/opt/homebrew/bin/agy",
        "/usr/local/bin/agy",
        "/Applications/Antigravity.app/Contents/Resources/app/bin/agy",
        "/usr/bin/agy"
    };
    for (size_t i = 0u; i < sizeof(kStdPaths) / sizeof(kStdPaths[0]); i++) {
        if (agy_is_executable_file(kStdPaths[i])) {
            (void)snprintf(out_path, out_cap, "%s", kStdPaths[i]);
            return true;
        }
    }
    return false;
}

char *agy_acp_build_prompt_blocks(
    const char *text,
    const char *const *image_paths,
    size_t image_count,
    const char *home_dir,
    size_t *out_len
) {
    if (out_len) {
        *out_len = 0u;
    }
    bool has_text = (text && text[0] != '\0');
    if (!has_text && image_count == 0u) {
        return NULL;
    }
    if (image_count > 12u || (image_count > 0u && (!image_paths || !home_dir || home_dir[0] == '\0'))) {
        return NULL;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return NULL;
    }
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    yyjson_mut_doc_set_root(doc, arr);

    if (has_text) {
        yyjson_mut_val *tb = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, tb, "type", "text");
        yyjson_mut_obj_add_strcpy(doc, tb, "text", text);
        yyjson_mut_arr_add_val(arr, tb);
    }

    size_t total_bytes = 0u;
    for (size_t i = 0u; i < image_count; i++) {
        const char *ipath = image_paths[i];
        if (!agy_valid_upload_file(home_dir, ipath)) {
            yyjson_mut_doc_free(doc);
            return NULL;
        }
        uint8_t *raw = NULL;
        size_t raw_len = 0u;
        if (!read_file_bounded(ipath, MAX_UPLOAD_BYTES, &raw, &raw_len) ||
            !raw || raw_len == 0u || raw_len > (size_t)INT_MAX / 2u ||
            raw_len > AGY_MAX_MEDIA_TOTAL_BYTES - total_bytes) {
            free(raw);
            yyjson_mut_doc_free(doc);
            return NULL;
        }
        const char *mime = agy_detect_image_mime(raw, raw_len);
        if (!mime) {
            free(raw);
            yyjson_mut_doc_free(doc);
            return NULL;
        }
        size_t b64_cap = ((raw_len + 2u) / 3u) * 4u + 1u;
        unsigned char *b64 = (unsigned char *)malloc(b64_cap);
        if (!b64) {
            free(raw);
            yyjson_mut_doc_free(doc);
            return NULL;
        }
        int b64_len = EVP_EncodeBlock(b64, raw, (int)raw_len);
        free(raw);
        if (b64_len <= 0) {
            free(b64);
            yyjson_mut_doc_free(doc);
            return NULL;
        }
        yyjson_mut_val *ib = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, ib, "type", "image");
        yyjson_mut_obj_add_strncpy(doc, ib, "data", (const char *)b64, (size_t)b64_len);
        yyjson_mut_obj_add_strcpy(doc, ib, "mimeType", mime);
        yyjson_mut_arr_add_val(arr, ib);
        free(b64);
        total_bytes += raw_len;
    }

    char *out = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    return out;
}

/* --- Lazy agy ACP JSON-RPC 2.0 client (stdio transport) --- */

#define AGY_ACP_MAX_LINE_BYTES (16u * 1024u * 1024u)
#define AGY_ACP_STDERR_CAP     8192u

typedef struct AcpPendingCall {
    int64_t id;
    bool done;
    bool failed;
    int rpc_err_code;
    char err_msg[256];
    char *result_json;
    size_t result_len;
    pthread_cond_t cond;
    struct AcpPendingCall *next;
} AcpPendingCall;

typedef struct AcpServerReq {
    char req_key[64];
    char raw_id_json[64];
    char session_id[128];
    char method[64];
} AcpServerReq;

typedef struct AcpEventNode {
    bool is_barrier;
    pthread_mutex_t *barrier_mu;
    pthread_cond_t *barrier_cond;
    bool *barrier_done;

    AgyAcpEventKind kind;
    char *req_id;
    char *params_json;
    size_t params_len;
    struct AcpEventNode *next;
} AcpEventNode;

struct AgyAcpClient {
    pid_t pid;
    int stdin_fd;
    int stdout_fd;
    int stderr_fd;
    int wake_pipe[2];

    pthread_mutex_t write_mu;
    bool stdin_closed;

    pthread_mutex_t mu;
    int64_t next_id;
    AcpPendingCall *pending_head;
    AcpServerReq *server_reqs;
    size_t server_req_count;
    size_t server_req_cap;
    char close_err[256];
    char stderr_ring[AGY_ACP_STDERR_CAP];
    size_t stderr_len;

    atomic_bool closed_flag;
    atomic_bool supports_resume_flag;
    atomic_bool stop;
    atomic_bool suppress_close_cb;
    atomic_uint_least64_t last_rpc_ms;

    pthread_mutex_t ev_mu;
    pthread_cond_t ev_cv;
    AcpEventNode *ev_head;
    AcpEventNode *ev_tail;
    bool ev_closed;
    AgyAcpEventFn on_event;
    void *event_ctx;

    pthread_t reader_thread;
    bool reader_started;
    pthread_t dispatch_thread;
    bool dispatch_started;
};

static char *acp_strdup_n(const char *s, size_t n) {
    if (!s) {
        return NULL;
    }
    char *p = (char *)malloc(n + 1u);
    if (!p) {
        return NULL;
    }
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static bool acp_valid_app_dir(const char *dir) {
    if (!dir || dir[0] == '\0' || dir[0] == '-' || dir[0] == '.') {
        return false;
    }
    size_t len = strlen(dir);
    if (len > 63u) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        unsigned char ch = (unsigned char)dir[i];
        bool ok = (ch >= 'a' && ch <= 'z') ||
                  (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') ||
                  ch == '-' || ch == '_' || ch == '.';
        if (!ok) {
            return false;
        }
    }
    return strstr(dir, "..") == NULL;
}

static void acp_set_fd_cloexec(int fd) {
    if (fd >= 0) {
        int fl = fcntl(fd, F_GETFD, 0);
        if (fl >= 0) {
            (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
        }
    }
}

static void acp_set_fd_nonblock(int fd) {
    if (fd >= 0) {
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) {
            (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        }
    }
}

static void acp_wake_reader(AgyAcpClient *c) {
    if (c && c->wake_pipe[1] >= 0) {
        uint8_t b = 1u;
        ssize_t ignored = write(c->wake_pipe[1], &b, 1u);
        (void)ignored;
    }
}

static RelayStatus acp_write_line(AgyAcpClient *c, const char *json, size_t len) {
    if (!c || !json || len == 0u) {
        return STATUS_ERR_INVALID;
    }
    char *line = (char *)malloc(len + 1u);
    if (!line) {
        return STATUS_ERR_NOMEM;
    }
    memcpy(line, json, len);
    line[len] = '\n';
    size_t total = len + 1u;

    pthread_mutex_lock(&c->write_mu);
    if (c->stdin_closed || c->stdin_fd < 0) {
        pthread_mutex_unlock(&c->write_mu);
        free(line);
        return STATUS_ERR_IO;
    }

    size_t off = 0u;
    uint64_t deadline = monotonic_ms() + 10000u;
    RelayStatus st = STATUS_OK;
    while (off < total) {
        if (atomic_load_explicit(&c->stop, memory_order_acquire) ||
            atomic_load_explicit(&c->closed_flag, memory_order_acquire)) {
            st = STATUS_ERR_IO;
            break;
        }
        ssize_t wn = write(c->stdin_fd, line + off, total - off);
        if (wn > 0) {
            off += (size_t)wn;
            continue;
        }
        if (wn < 0 && errno == EINTR) {
            continue;
        }
        if (wn < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = monotonic_ms();
            if (now >= deadline) {
                st = STATUS_ERR_TIMEOUT;
                break;
            }
            struct pollfd pfd;
            pfd.fd = c->stdin_fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int prc = poll(&pfd, 1, 100);
            if (prc < 0 && errno != EINTR) {
                st = STATUS_ERR_IO;
                break;
            }
            if (prc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                st = STATUS_ERR_IO;
                break;
            }
            continue;
        }
        st = STATUS_ERR_IO;
        break;
    }
    pthread_mutex_unlock(&c->write_mu);
    free(line);
    return st;
}

static void acp_enqueue_node(AgyAcpClient *c, AcpEventNode *node) {
    if (!node) {
        return;
    }
    if (!c) {
        free(node->req_id);
        free(node->params_json);
        free(node);
        return;
    }
    pthread_mutex_lock(&c->ev_mu);
    if (c->ev_closed) {
        pthread_mutex_unlock(&c->ev_mu);
        if (node->is_barrier && node->barrier_mu && node->barrier_cond && node->barrier_done) {
            pthread_mutex_lock(node->barrier_mu);
            *node->barrier_done = true;
            pthread_cond_signal(node->barrier_cond);
            pthread_mutex_unlock(node->barrier_mu);
        }
        free(node->req_id);
        free(node->params_json);
        free(node);
        return;
    }
    node->next = NULL;
    if (c->ev_tail) {
        c->ev_tail->next = node;
    } else {
        c->ev_head = node;
    }
    c->ev_tail = node;
    pthread_cond_signal(&c->ev_cv);
    pthread_mutex_unlock(&c->ev_mu);
}

static void acp_write_rpc_error(AgyAcpClient *c, const char *raw_id_json, int code, const char *msg) {
    if (!c || !raw_id_json || raw_id_json[0] == '\0') {
        return;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_val(doc, root, "id", yyjson_mut_rawcpy(doc, raw_id_json));
    yyjson_mut_val *err_o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_int(doc, err_o, "code", code);
    yyjson_mut_obj_add_strcpy(doc, err_o, "message", msg ? msg : "method not supported");
    yyjson_mut_obj_add_val(doc, root, "error", err_o);
    size_t jlen = 0u;
    char *jstr = yyjson_mut_to_str(doc, &jlen);
    yyjson_mut_doc_free(doc);
    if (jstr) {
        (void)acp_write_line(c, jstr, jlen);
        free(jstr);
    }
}

static void acp_extract_id_strings(yyjson_val *id_val, char *key_out, size_t key_cap,
                                   char *raw_out, size_t raw_cap) {
    key_out[0] = '\0';
    raw_out[0] = '\0';
    if (!id_val || yyjson_is_null(id_val)) {
        return;
    }
    if (yyjson_is_str(id_val)) {
        (void)snprintf(key_out, key_cap, "%s", yyjson_get_str(id_val));
    } else if (yyjson_is_int(id_val)) {
        (void)snprintf(key_out, key_cap, "%lld", (long long)yyjson_get_sint(id_val));
    } else if (yyjson_is_uint(id_val)) {
        (void)snprintf(key_out, key_cap, "%llu", (unsigned long long)yyjson_get_uint(id_val));
    }
    size_t rlen = 0u;
    char *rstr = yyjson_val_write(id_val, 0, &rlen);
    if (rstr) {
        (void)snprintf(raw_out, raw_cap, "%s", rstr);
        if (key_out[0] == '\0') {
            (void)snprintf(key_out, key_cap, "%s", rstr);
        }
        free(rstr);
    }
}

static void acp_handle_line(AgyAcpClient *c, const char *line, size_t len) {
    while (len > 0u && (line[0] == ' ' || line[0] == '\t' || line[0] == '\r' || line[0] == '\n')) {
        line++;
        len--;
    }
    while (len > 0u && (line[len - 1u] == ' ' || line[len - 1u] == '\t' || line[len - 1u] == '\r' || line[len - 1u] == '\n')) {
        len--;
    }
    if (len < 2u || line[0] != '{') {
        return;
    }

    yyjson_doc *doc = yyjson_read(line, len, 0);
    if (!doc) {
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    atomic_store_explicit(&c->last_rpc_ms, monotonic_ms(), memory_order_release);

    yyjson_val *v_id = yyjson_obj_get(root, "id");
    yyjson_val *v_method = yyjson_obj_get(root, "method");
    bool has_id = (v_id != NULL && !yyjson_is_null(v_id));
    const char *method = yyjson_is_str(v_method) ? yyjson_get_str(v_method) : "";

    /* Case 1: JSON-RPC response to our outbound call */
    if (has_id && method[0] == '\0') {
        int64_t resp_id = -1;
        if (yyjson_is_int(v_id)) {
            resp_id = yyjson_get_sint(v_id);
        } else if (yyjson_is_str(v_id)) {
            const char *s = yyjson_get_str(v_id);
            char *endp = NULL;
            long long parsed = strtoll(s, &endp, 10);
            if (endp && *endp == '\0') {
                resp_id = (int64_t)parsed;
            }
        }
        yyjson_val *v_res = yyjson_obj_get(root, "result");
        yyjson_val *v_err = yyjson_obj_get(root, "error");

        pthread_mutex_lock(&c->mu);
        for (AcpPendingCall *pc = c->pending_head; pc != NULL; pc = pc->next) {
            if (pc->id == resp_id && !pc->done) {
                if (yyjson_is_obj(v_err)) {
                    pc->failed = true;
                    yyjson_val *ec = yyjson_obj_get(v_err, "code");
                    yyjson_val *em = yyjson_obj_get(v_err, "message");
                    pc->rpc_err_code = yyjson_is_int(ec) ? (int)yyjson_get_sint(ec) : -1;
                    if (yyjson_is_str(em) && yyjson_get_str(em)[0] != '\0') {
                        (void)snprintf(pc->err_msg, sizeof(pc->err_msg), "%s", yyjson_get_str(em));
                    } else {
                        (void)snprintf(pc->err_msg, sizeof(pc->err_msg), "ACP RPC error %d", pc->rpc_err_code);
                    }
                } else if (v_res != NULL) {
                    size_t rlen = 0u;
                    char *rstr = yyjson_val_write(v_res, 0, &rlen);
                    pc->result_json = rstr;
                    pc->result_len = rstr ? rlen : 0u;
                }
                pc->done = true;
                pthread_cond_signal(&pc->cond);
                break;
            }
        }
        pthread_mutex_unlock(&c->mu);
        yyjson_doc_free(doc);
        return;
    }

    /* Case 2: JSON-RPC notification from server */
    if (!has_id && method[0] != '\0') {
        if (strcmp(method, "session/update") == 0) {
            yyjson_val *params = yyjson_obj_get(root, "params");
            if (yyjson_is_obj(params)) {
                size_t plen = 0u;
                char *pstr = yyjson_val_write(params, 0, &plen);
                if (pstr) {
                    AcpEventNode *node = (AcpEventNode *)calloc(1u, sizeof(AcpEventNode));
                    if (node) {
                        node->kind = AGY_ACP_EV_UPDATE;
                        node->params_json = pstr;
                        node->params_len = plen;
                        acp_enqueue_node(c, node);
                    } else {
                        free(pstr);
                    }
                }
            }
        }
        yyjson_doc_free(doc);
        return;
    }

    /* Case 3: Interactive JSON-RPC request from server */
    if (has_id && method[0] != '\0') {
        char req_key[64];
        char raw_id[64];
        acp_extract_id_strings(v_id, req_key, sizeof(req_key), raw_id, sizeof(raw_id));

        bool is_perm = (strcmp(method, "session/request_permission") == 0);
        bool is_elicit = (strcmp(method, "elicitation/create") == 0);
        if (!is_perm && !is_elicit) {
            char emsg[128];
            (void)snprintf(emsg, sizeof(emsg), "method not supported: %s", method);
            acp_write_rpc_error(c, raw_id, -32601, emsg);
            yyjson_doc_free(doc);
            return;
        }

        yyjson_val *params = yyjson_obj_get(root, "params");
        const char *sid = "";
        if (yyjson_is_obj(params)) {
            yyjson_val *vs = yyjson_obj_get(params, "sessionId");
            if (yyjson_is_str(vs)) {
                sid = yyjson_get_str(vs);
            }
            if (sid[0] == '\0') {
                yyjson_val *vm = yyjson_obj_get(params, "_meta");
                if (yyjson_is_obj(vm)) {
                    yyjson_val *vms = yyjson_obj_get(vm, "sessionId");
                    if (yyjson_is_str(vms)) {
                        sid = yyjson_get_str(vms);
                    } else {
                        yyjson_val *va = yyjson_obj_get(vm, "antigravity");
                        yyjson_val *vas = yyjson_is_obj(va) ? yyjson_obj_get(va, "sessionId") : NULL;
                        if (yyjson_is_str(vas)) {
                            sid = yyjson_get_str(vas);
                        }
                    }
                }
            }
        }

        pthread_mutex_lock(&c->mu);
        if (c->server_req_count == c->server_req_cap) {
            size_t ncap = c->server_req_cap > 0u ? c->server_req_cap * 2u : 8u;
            AcpServerReq *grown = (AcpServerReq *)realloc(c->server_reqs, ncap * sizeof(*grown));
            if (grown) {
                c->server_reqs = grown;
                c->server_req_cap = ncap;
            }
        }
        if (c->server_req_count < c->server_req_cap) {
            AcpServerReq *sr = &c->server_reqs[c->server_req_count++];
            memset(sr, 0, sizeof(*sr));
            (void)snprintf(sr->req_key, sizeof(sr->req_key), "%s", req_key);
            (void)snprintf(sr->raw_id_json, sizeof(sr->raw_id_json), "%s", raw_id);
            (void)snprintf(sr->session_id, sizeof(sr->session_id), "%s", sid);
            (void)snprintf(sr->method, sizeof(sr->method), "%s", method);
        }
        pthread_mutex_unlock(&c->mu);

        size_t plen = 0u;
        char *pstr = yyjson_is_obj(params) ? yyjson_val_write(params, 0, &plen) : acp_strdup_n("{}", 2u);
        if (pstr) {
            AcpEventNode *node = (AcpEventNode *)calloc(1u, sizeof(AcpEventNode));
            if (node) {
                node->kind = is_perm ? AGY_ACP_EV_PERMISSION : AGY_ACP_EV_ELICITATION;
                node->req_id = acp_strdup_n(req_key, strlen(req_key));
                node->params_json = pstr;
                node->params_len = plen;
                acp_enqueue_node(c, node);
            } else {
                free(pstr);
            }
        }
    }

    yyjson_doc_free(doc);
}

static void acp_append_stderr(AgyAcpClient *c, const char *data, size_t len) {
    if (!c || !data || len == 0u) {
        return;
    }
    pthread_mutex_lock(&c->mu);
    size_t max_cap = sizeof(c->stderr_ring) - 1u;
    if (len >= max_cap) {
        memcpy(c->stderr_ring, data + (len - max_cap), max_cap);
        c->stderr_len = max_cap;
    } else {
        if (c->stderr_len + len > max_cap) {
            size_t drop = (c->stderr_len + len) - max_cap;
            memmove(c->stderr_ring, c->stderr_ring + drop, c->stderr_len - drop);
            c->stderr_len -= drop;
        }
        memcpy(c->stderr_ring + c->stderr_len, data, len);
        c->stderr_len += len;
    }
    c->stderr_ring[c->stderr_len] = '\0';
    pthread_mutex_unlock(&c->mu);
}

static void *acp_reader_thread_main(void *arg) {
    AgyAcpClient *c = (AgyAcpClient *)arg;
    StrBuf line_buf;
    strbuf_init(&line_buf);
    bool line_overflow = false;
    bool stdout_eof = false;
    bool stderr_eof = (c->stderr_fd < 0);

    uint8_t tmp[16384];

    while (!stdout_eof && !atomic_load_explicit(&c->stop, memory_order_acquire)) {
        struct pollfd pfds[3];
        nfds_t nfds = 0;
        int idx_out = -1;
        int idx_err = -1;
        int idx_wake = -1;

        if (c->stdout_fd >= 0 && !stdout_eof) {
            idx_out = (int)nfds;
            pfds[nfds].fd = c->stdout_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (c->stderr_fd >= 0 && !stderr_eof) {
            idx_err = (int)nfds;
            pfds[nfds].fd = c->stderr_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (c->wake_pipe[0] >= 0) {
            idx_wake = (int)nfds;
            pfds[nfds].fd = c->wake_pipe[0];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (nfds == 0) {
            break;
        }

        int prc = poll(pfds, nfds, 250);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (prc == 0) {
            continue;
        }

        if (idx_wake >= 0 && (pfds[idx_wake].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            uint8_t drain[32];
            while (read(c->wake_pipe[0], drain, sizeof(drain)) > 0) {}
            if (atomic_load_explicit(&c->stop, memory_order_acquire)) {
                break;
            }
        }

        if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            for (;;) {
                ssize_t en = read(c->stderr_fd, tmp, sizeof(tmp));
                if (en > 0) {
                    acp_append_stderr(c, (const char *)tmp, (size_t)en);
                    continue;
                }
                if (en == 0) {
                    stderr_eof = true;
                } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    stderr_eof = true;
                }
                break;
            }
        }

        if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            for (;;) {
                ssize_t rn = read(c->stdout_fd, tmp, sizeof(tmp));
                if (rn > 0) {
                    size_t off = 0u;
                    size_t total = (size_t)rn;
                    while (off < total) {
                        const uint8_t *nl = (const uint8_t *)memchr(tmp + off, '\n', total - off);
                        if (!nl) {
                            size_t chunk = total - off;
                            if (!line_overflow) {
                                if (line_buf.len + chunk > AGY_ACP_MAX_LINE_BYTES) {
                                    line_overflow = true;
                                    line_buf.len = 0u;
                                } else if (!strbuf_append(&line_buf, tmp + off, chunk)) {
                                    line_overflow = true;
                                    line_buf.len = 0u;
                                }
                            }
                            break;
                        }
                        size_t chunk = (size_t)(nl - (tmp + off));
                        if (!line_overflow) {
                            if (line_buf.len + chunk <= AGY_ACP_MAX_LINE_BYTES &&
                                strbuf_append(&line_buf, tmp + off, chunk)) {
                                if (line_buf.data && line_buf.len > 0u) {
                                    acp_handle_line(c, line_buf.data, line_buf.len);
                                }
                            }
                        }
                        if (line_buf.cap > AGY_STREAM_SHRINK_THRESHOLD) {
                            strbuf_free(&line_buf);
                        } else {
                            line_buf.len = 0u;
                            if (line_buf.data) {
                                line_buf.data[0] = '\0';
                            }
                        }
                        line_overflow = false;
                        off += chunk + 1u;
                    }
                    continue;
                }
                if (rn == 0) {
                    stdout_eof = true;
                } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    stdout_eof = true;
                }
                break;
            }
        }
    }

    if (!line_overflow && line_buf.data && line_buf.len > 0u) {
        acp_handle_line(c, line_buf.data, line_buf.len);
    }
    strbuf_free(&line_buf);

    /* Mark closed and wake all pending outbound RPC callers */
    atomic_store_explicit(&c->closed_flag, true, memory_order_release);

    pthread_mutex_lock(&c->mu);
    if (c->close_err[0] == '\0') {
        if (c->stderr_len > 0u) {
            (void)snprintf(c->close_err, sizeof(c->close_err), "agy acp exited: %.180s", c->stderr_ring);
        } else {
            (void)snprintf(c->close_err, sizeof(c->close_err), "Antigravity ACP connection closed");
        }
    }
    for (AcpPendingCall *pc = c->pending_head; pc != NULL; pc = pc->next) {
        if (!pc->done) {
            pc->failed = true;
            pc->rpc_err_code = -1;
            (void)snprintf(pc->err_msg, sizeof(pc->err_msg), "%s", c->close_err);
            pc->done = true;
            pthread_cond_signal(&pc->cond);
        }
    }
    pthread_mutex_unlock(&c->mu);

    pthread_mutex_lock(&c->ev_mu);
    c->ev_closed = true;
    pthread_cond_broadcast(&c->ev_cv);
    pthread_mutex_unlock(&c->ev_mu);
    return NULL;
}

static void *acp_dispatch_thread_main(void *arg) {
    AgyAcpClient *c = (AgyAcpClient *)arg;
    for (;;) {
        pthread_mutex_lock(&c->ev_mu);
        while (!c->ev_head && !c->ev_closed) {
            pthread_cond_wait(&c->ev_cv, &c->ev_mu);
        }
        AcpEventNode *node = c->ev_head;
        if (!node) {
            pthread_mutex_unlock(&c->ev_mu);
            break;
        }
        c->ev_head = node->next;
        if (!c->ev_head) {
            c->ev_tail = NULL;
        }
        pthread_mutex_unlock(&c->ev_mu);

        if (node->is_barrier) {
            if (node->barrier_mu && node->barrier_cond && node->barrier_done) {
                pthread_mutex_lock(node->barrier_mu);
                *node->barrier_done = true;
                pthread_cond_signal(node->barrier_cond);
                pthread_mutex_unlock(node->barrier_mu);
            }
        } else if (c->on_event) {
            c->on_event(c->event_ctx, node->kind, node->req_id,
                        node->params_json, node->params_len, NULL);
        }
        free(node->req_id);
        free(node->params_json);
        free(node);
    }

    if (c->on_event && !atomic_load_explicit(&c->suppress_close_cb, memory_order_acquire)) {
        char err_copy[256];
        pthread_mutex_lock(&c->mu);
        (void)snprintf(err_copy, sizeof(err_copy), "%s", c->close_err);
        pthread_mutex_unlock(&c->mu);
        c->on_event(c->event_ctx, AGY_ACP_EV_CLOSE, NULL, NULL, 0u, err_copy);
    }
    return NULL;
}

static bool acp_val_is_present(yyjson_val *v) {
    return v != NULL && !yyjson_is_null(v) && !(yyjson_is_bool(v) && !yyjson_get_bool(v));
}

AgyAcpClient *agy_acp_start(const AgyAcpConfig *cfg, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap > 0u) {
        err_buf[0] = '\0';
    }
    if (!cfg || !cfg->bin_path || cfg->bin_path[0] == '\0') {
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "Antigravity CLI (agy) not found on this computer");
        }
        return NULL;
    }
    const char *app_dir = (cfg->app_data_dir && cfg->app_data_dir[0] != '\0')
        ? cfg->app_data_dir : "antigravity";
    if (!acp_valid_app_dir(app_dir)) {
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "Invalid Antigravity app-data-dir");
        }
        return NULL;
    }

    int in_p[2] = { -1, -1 };
    int out_p[2] = { -1, -1 };
    int err_p[2] = { -1, -1 };
    int wake_p[2] = { -1, -1 };
#ifdef _WIN32
    if (pipe(in_p) != 0 || pipe(out_p) != 0 || pipe(err_p) != 0 || fc_wakeup_pipe(wake_p) != 0) {
#else
    if (pipe(in_p) != 0 || pipe(out_p) != 0 || pipe(err_p) != 0 || pipe(wake_p) != 0) {
#endif
        if (in_p[0] >= 0) close(in_p[0]);
        if (in_p[1] >= 0) close(in_p[1]);
        if (out_p[0] >= 0) close(out_p[0]);
        if (out_p[1] >= 0) close(out_p[1]);
        if (err_p[0] >= 0) close(err_p[0]);
        if (err_p[1] >= 0) close(err_p[1]);
        if (wake_p[0] >= 0) close(wake_p[0]);
        if (wake_p[1] >= 0) close(wake_p[1]);
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "Failed creating pipes for agy acp");
        }
        return NULL;
    }

    acp_set_fd_cloexec(in_p[0]);
    acp_set_fd_cloexec(in_p[1]);
    acp_set_fd_cloexec(out_p[0]);
    acp_set_fd_cloexec(out_p[1]);
    acp_set_fd_cloexec(err_p[0]);
    acp_set_fd_cloexec(err_p[1]);
    acp_set_fd_cloexec(wake_p[0]);
    acp_set_fd_cloexec(wake_p[1]);
    acp_set_fd_nonblock(in_p[1]);
    acp_set_fd_nonblock(out_p[0]);
    acp_set_fd_nonblock(err_p[0]);
    acp_set_fd_nonblock(wake_p[0]);
    acp_set_fd_nonblock(wake_p[1]);

    posix_spawn_file_actions_t fa;
    if (posix_spawn_file_actions_init(&fa) != 0) {
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        close(wake_p[0]); close(wake_p[1]);
        return NULL;
    }
    if (cfg->cwd && cfg->cwd[0] != '\0') {
        struct stat cst;
        if (stat(cfg->cwd, &cst) == 0 && S_ISDIR(cst.st_mode)) {
            (void)SPAWN_ADDCHDIR(&fa, cfg->cwd);
        }
    }
    (void)posix_spawn_file_actions_adddup2(&fa, in_p[0], STDIN_FILENO);
    (void)posix_spawn_file_actions_adddup2(&fa, out_p[1], STDOUT_FILENO);
    (void)posix_spawn_file_actions_adddup2(&fa, err_p[1], STDERR_FILENO);

    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&fa);
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        close(wake_p[0]); close(wake_p[1]);
        return NULL;
    }
    short sflags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    sflags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    (void)posix_spawnattr_setflags(&attr, sflags);
    (void)posix_spawnattr_setpgroup(&attr, 0);

    char *argv_buf[8];
    size_t argc = 0u;
    argv_buf[argc++] = (char *)cfg->bin_path;
    argv_buf[argc++] = (char *)"acp";
    argv_buf[argc++] = (char *)"--app-data-dir";
    argv_buf[argc++] = (char *)app_dir;
    argv_buf[argc++] = (char *)"--disable-telemetry";
    if (cfg->skip_permissions) {
        argv_buf[argc++] = (char *)"--dangerously-skip-permissions";
    }
    argv_buf[argc] = NULL;

    pid_t pid = -1;
    int rc = posix_spawn(&pid, cfg->bin_path, &fa, &attr, argv_buf, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);

    close(in_p[0]);
    close(out_p[1]);
    close(err_p[1]);

    if (rc != 0 || pid <= 0) {
        close(in_p[1]);
        close(out_p[0]);
        close(err_p[0]);
        close(wake_p[0]);
        close(wake_p[1]);
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "Failed starting agy acp: %s", strerror(rc));
        }
        return NULL;
    }

    AgyAcpClient *c = (AgyAcpClient *)calloc(1u, sizeof(AgyAcpClient));
    if (!c) {
        close(in_p[1]);
        close(out_p[0]);
        close(err_p[0]);
        close(wake_p[0]);
        close(wake_p[1]);
        (void)kill(-pid, SIGKILL);
        int wst = 0;
        while (waitpid(pid, &wst, 0) < 0 && errno == EINTR) {}
        return NULL;
    }

    c->pid = pid;
    c->stdin_fd = in_p[1];
    c->stdout_fd = out_p[0];
    c->stderr_fd = err_p[0];
    c->wake_pipe[0] = wake_p[0];
    c->wake_pipe[1] = wake_p[1];
    c->on_event = cfg->on_event;
    c->event_ctx = cfg->event_ctx;

    pthread_mutex_init(&c->write_mu, NULL);
    pthread_mutex_init(&c->mu, NULL);
    pthread_mutex_init(&c->ev_mu, NULL);
    pthread_cond_init(&c->ev_cv, NULL);
    atomic_init(&c->closed_flag, false);
    atomic_init(&c->supports_resume_flag, false);
    atomic_init(&c->stop, false);
    atomic_init(&c->suppress_close_cb, true);
    atomic_init(&c->last_rpc_ms, monotonic_ms());

    if (pthread_create(&c->dispatch_thread, NULL, acp_dispatch_thread_main, c) == 0) {
        c->dispatch_started = true;
    }
    if (pthread_create(&c->reader_thread, NULL, acp_reader_thread_main, c) == 0) {
        c->reader_started = true;
    }
    if (!c->dispatch_started || !c->reader_started) {
        agy_acp_close(c);
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "Failed starting agy acp worker threads");
        }
        return NULL;
    }

    /* Perform ACP v1 initialize handshake */
    const char *init_params =
        "{\"protocolVersion\":1,"
        "\"clientInfo\":{\"name\":\"fastcontrol\",\"version\":\"" RELAY_VERSION_STR "\"},"
        "\"clientCapabilities\":{\"elicitation\":{\"form\":{}}}}";
    char *init_res = NULL;
    size_t init_len = 0u;
    int rpc_code = 0;
    char init_err[256];
    init_err[0] = '\0';

    RelayStatus st = agy_acp_call(
        c, "initialize", init_params, strlen(init_params),
        20000, &init_res, &init_len, &rpc_code, init_err, sizeof(init_err)
    );
    if (st != STATUS_OK) {
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "%s",
                           init_err[0] ? init_err : "Antigravity ACP initialize handshake failed");
        }
        free(init_res);
        agy_acp_close(c);
        return NULL;
    }

    if (init_res && init_len > 0u) {
        yyjson_doc *idoc = yyjson_read(init_res, init_len, 0);
        if (idoc) {
            yyjson_val *ir = yyjson_doc_get_root(idoc);
            yyjson_val *acaps = yyjson_obj_get(ir, "agentCapabilities");
            yyjson_val *scaps = yyjson_obj_get(acaps, "sessionCapabilities");
            yyjson_val *scaps_s = yyjson_obj_get(acaps, "session_capabilities");
            bool can_resume = acp_val_is_present(yyjson_obj_get(scaps, "resume")) ||
                              acp_val_is_present(yyjson_obj_get(scaps_s, "resume"));
            atomic_store_explicit(&c->supports_resume_flag, can_resume, memory_order_release);
            yyjson_doc_free(idoc);
        }
    }
    free(init_res);

    atomic_store_explicit(&c->suppress_close_cb, false, memory_order_release);
    return c;
}

bool agy_acp_is_closed(const AgyAcpClient *c) {
    if (!c) {
        return true;
    }
    return atomic_load_explicit(&c->closed_flag, memory_order_acquire);
}

bool agy_acp_supports_resume(const AgyAcpClient *c) {
    if (!c) {
        return false;
    }
    return atomic_load_explicit(&c->supports_resume_flag, memory_order_acquire);
}

uint64_t agy_acp_last_rpc_ms(const AgyAcpClient *c) {
    if (!c) {
        return 0u;
    }
    return (uint64_t)atomic_load_explicit(&c->last_rpc_ms, memory_order_acquire);
}

void agy_acp_touch(AgyAcpClient *c) {
    if (!c) {
        return;
    }
    atomic_store_explicit(&c->last_rpc_ms, monotonic_ms(), memory_order_release);
}

RelayStatus agy_acp_call(
    AgyAcpClient *c,
    const char *method,
    const char *params_json,
    size_t params_len,
    int timeout_ms,
    char **out_result_json,
    size_t *out_result_len,
    int *out_rpc_err_code,
    char *err_buf,
    size_t err_cap
) {
    if (out_result_json) *out_result_json = NULL;
    if (out_result_len) *out_result_len = 0u;
    if (out_rpc_err_code) *out_rpc_err_code = 0;
    if (err_buf && err_cap > 0u) err_buf[0] = '\0';

    if (!c || !method || method[0] == '\0') {
        return STATUS_ERR_INVALID;
    }

    AcpPendingCall *pc = (AcpPendingCall *)calloc(1u, sizeof(AcpPendingCall));
    if (!pc) {
        return STATUS_ERR_NOMEM;
    }
    pthread_cond_init(&pc->cond, NULL);

    pthread_mutex_lock(&c->mu);
    if (atomic_load_explicit(&c->closed_flag, memory_order_acquire)) {
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "%s",
                           c->close_err[0] ? c->close_err : "Antigravity ACP client closed");
        }
        pthread_mutex_unlock(&c->mu);
        pthread_cond_destroy(&pc->cond);
        free(pc);
        return STATUS_ERR_IO;
    }
    pc->id = ++c->next_id;
    pc->next = c->pending_head;
    c->pending_head = pc;
    pthread_mutex_unlock(&c->mu);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        pthread_mutex_lock(&c->mu);
        AcpPendingCall **pp = &c->pending_head;
        while (*pp) {
            if (*pp == pc) { *pp = pc->next; break; }
            pp = &(*pp)->next;
        }
        pthread_mutex_unlock(&c->mu);
        pthread_cond_destroy(&pc->cond);
        free(pc);
        return STATUS_ERR_NOMEM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_sint(doc, root, "id", pc->id);
    yyjson_mut_obj_add_strcpy(doc, root, "method", method);
    if (params_json && params_len > 0u) {
        yyjson_mut_obj_add_val(doc, root, "params", yyjson_mut_rawncpy(doc, params_json, params_len));
    }
    size_t req_len = 0u;
    char *req_str = yyjson_mut_to_str(doc, &req_len);
    yyjson_mut_doc_free(doc);

    RelayStatus wst = req_str ? acp_write_line(c, req_str, req_len) : STATUS_ERR_NOMEM;
    free(req_str);
    if (wst != STATUS_OK) {
        pthread_mutex_lock(&c->mu);
        AcpPendingCall **pp = &c->pending_head;
        while (*pp) {
            if (*pp == pc) { *pp = pc->next; break; }
            pp = &(*pp)->next;
        }
        pthread_mutex_unlock(&c->mu);
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "Failed writing ACP request %s", method);
        }
        pthread_cond_destroy(&pc->cond);
        free(pc->result_json);
        free(pc);
        return wst;
    }

    atomic_store_explicit(&c->last_rpc_ms, monotonic_ms(), memory_order_release);

    struct timespec absts;
    bool has_deadline = (timeout_ms > 0);
    if (has_deadline) {
        (void)clock_gettime(CLOCK_REALTIME, &absts);
        absts.tv_sec += timeout_ms / 1000;
        absts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (absts.tv_nsec >= 1000000000L) {
            absts.tv_sec += 1;
            absts.tv_nsec -= 1000000000L;
        }
    }

    bool timed_out = false;
    pthread_mutex_lock(&c->mu);
    while (!pc->done && !atomic_load_explicit(&c->closed_flag, memory_order_acquire)) {
        if (has_deadline) {
            int wrc = pthread_cond_timedwait(&pc->cond, &c->mu, &absts);
            if (wrc == ETIMEDOUT) {
                timed_out = true;
                break;
            }
        } else {
            (void)pthread_cond_wait(&pc->cond, &c->mu);
        }
    }
    AcpPendingCall **pp = &c->pending_head;
    while (*pp) {
        if (*pp == pc) {
            *pp = pc->next;
            break;
        }
        pp = &(*pp)->next;
    }
    bool done = pc->done;
    bool failed = pc->failed;
    int rcode = pc->rpc_err_code;
    char emsg[256];
    (void)snprintf(emsg, sizeof(emsg), "%s", pc->err_msg);
    char *rjson = pc->result_json;
    size_t rlen = pc->result_len;
    pc->result_json = NULL;
    pthread_mutex_unlock(&c->mu);

    pthread_cond_destroy(&pc->cond);
    free(pc);

    if (timed_out && !done) {
        free(rjson);
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "Antigravity ACP call %s timed out", method);
        }
        return STATUS_ERR_TIMEOUT;
    }
    if (!done || failed) {
        free(rjson);
        if (out_rpc_err_code) {
            *out_rpc_err_code = rcode;
        }
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "%s",
                           emsg[0] ? emsg : "Antigravity ACP call failed");
        }
        return failed && rcode != 0 ? STATUS_ERR_PROTO : STATUS_ERR_IO;
    }

    if (out_result_json) {
        *out_result_json = rjson;
        if (out_result_len) *out_result_len = rlen;
    } else {
        free(rjson);
    }
    return STATUS_OK;
}

RelayStatus agy_acp_notify(
    AgyAcpClient *c,
    const char *method,
    const char *params_json,
    size_t params_len
) {
    if (!c || !method || method[0] == '\0') {
        return STATUS_ERR_INVALID;
    }
    if (atomic_load_explicit(&c->closed_flag, memory_order_acquire)) {
        return STATUS_ERR_IO;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return STATUS_ERR_NOMEM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_strcpy(doc, root, "method", method);
    if (params_json && params_len > 0u) {
        yyjson_mut_obj_add_val(doc, root, "params", yyjson_mut_rawncpy(doc, params_json, params_len));
    }
    size_t len = 0u;
    char *jstr = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    if (!jstr) {
        return STATUS_ERR_NOMEM;
    }
    RelayStatus st = acp_write_line(c, jstr, len);
    free(jstr);
    if (st == STATUS_OK) {
        atomic_store_explicit(&c->last_rpc_ms, monotonic_ms(), memory_order_release);
    }
    return st;
}

static bool acp_pop_server_req(
    AgyAcpClient *c,
    const char *req_id,
    const char *expected_method,
    AcpServerReq *out
) {
    if (!c || !req_id || req_id[0] == '\0' || !out) {
        return false;
    }
    bool found = false;
    pthread_mutex_lock(&c->mu);
    for (size_t i = 0u; i < c->server_req_count; i++) {
        if (strcmp(c->server_reqs[i].req_key, req_id) == 0 &&
            (!expected_method || strcmp(c->server_reqs[i].method, expected_method) == 0)) {
            *out = c->server_reqs[i];
            if (i + 1u < c->server_req_count) {
                memmove(&c->server_reqs[i], &c->server_reqs[i + 1u],
                        (c->server_req_count - i - 1u) * sizeof(AcpServerReq));
            }
            c->server_req_count--;
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&c->mu);
    return found;
}

RelayStatus agy_acp_respond_permission(
    AgyAcpClient *c,
    const char *req_id,
    const char *option_id,
    bool cancelled
) {
    AcpServerReq sr;
    memset(&sr, 0, sizeof(sr));
    if (!acp_pop_server_req(c, req_id, "session/request_permission", &sr)) {
        return STATUS_ERR_NOT_FOUND;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return STATUS_ERR_NOMEM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_val(doc, root, "id", yyjson_mut_rawcpy(doc, sr.raw_id_json));
    yyjson_mut_val *res = yyjson_mut_obj(doc);
    yyjson_mut_val *outcome = yyjson_mut_obj(doc);
    if (cancelled || !option_id || option_id[0] == '\0') {
        yyjson_mut_obj_add_str(doc, outcome, "outcome", "cancelled");
    } else {
        yyjson_mut_obj_add_str(doc, outcome, "outcome", "selected");
        yyjson_mut_obj_add_strcpy(doc, outcome, "optionId", option_id);
    }
    yyjson_mut_obj_add_val(doc, res, "outcome", outcome);
    yyjson_mut_obj_add_val(doc, root, "result", res);
    size_t len = 0u;
    char *jstr = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    if (!jstr) {
        return STATUS_ERR_NOMEM;
    }
    RelayStatus st = acp_write_line(c, jstr, len);
    free(jstr);
    if (st == STATUS_OK) {
        atomic_store_explicit(&c->last_rpc_ms, monotonic_ms(), memory_order_release);
    }
    return st;
}

RelayStatus agy_acp_respond_elicitation(
    AgyAcpClient *c,
    const char *req_id,
    const char *action,
    const char *content_json,
    size_t content_len
) {
    const char *act = (action && action[0] != '\0') ? action : "cancel";
    if (strcmp(act, "accept") != 0 && strcmp(act, "decline") != 0 && strcmp(act, "cancel") != 0) {
        return STATUS_ERR_INVALID;
    }
    AcpServerReq sr;
    memset(&sr, 0, sizeof(sr));
    if (!acp_pop_server_req(c, req_id, "elicitation/create", &sr)) {
        return STATUS_ERR_NOT_FOUND;
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return STATUS_ERR_NOMEM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
    yyjson_mut_obj_add_val(doc, root, "id", yyjson_mut_rawcpy(doc, sr.raw_id_json));
    yyjson_mut_val *res = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, res, "action", act);
    if (strcmp(act, "accept") == 0) {
        if (content_json && content_len > 0u) {
            yyjson_mut_obj_add_val(doc, res, "content",
                                   yyjson_mut_rawncpy(doc, content_json, content_len));
        } else {
            yyjson_mut_obj_add_val(doc, res, "content", yyjson_mut_obj(doc));
        }
    }
    yyjson_mut_obj_add_val(doc, root, "result", res);
    size_t len = 0u;
    char *jstr = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    if (!jstr) {
        return STATUS_ERR_NOMEM;
    }
    RelayStatus st = acp_write_line(c, jstr, len);
    free(jstr);
    if (st == STATUS_OK) {
        atomic_store_explicit(&c->last_rpc_ms, monotonic_ms(), memory_order_release);
    }
    return st;
}

void agy_acp_cancel_pending(AgyAcpClient *c, const char *session_id) {
    if (!c) {
        return;
    }
    AcpServerReq *to_cancel = NULL;
    size_t cancel_n = 0u;

    pthread_mutex_lock(&c->mu);
    if (c->server_req_count > 0u) {
        to_cancel = (AcpServerReq *)calloc(c->server_req_count, sizeof(AcpServerReq));
        if (to_cancel) {
            size_t wi = 0u;
            for (size_t i = 0u; i < c->server_req_count; i++) {
                bool match = (!session_id || session_id[0] == '\0' ||
                              strcmp(c->server_reqs[i].session_id, session_id) == 0);
                if (match) {
                    to_cancel[cancel_n++] = c->server_reqs[i];
                } else {
                    c->server_reqs[wi++] = c->server_reqs[i];
                }
            }
            c->server_req_count = wi;
        }
    }
    pthread_mutex_unlock(&c->mu);

    for (size_t i = 0u; i < cancel_n; i++) {
        yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
        if (!doc) {
            continue;
        }
        yyjson_mut_val *root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
        yyjson_mut_obj_add_val(doc, root, "id", yyjson_mut_rawcpy(doc, to_cancel[i].raw_id_json));
        yyjson_mut_val *res = yyjson_mut_obj(doc);
        if (strcmp(to_cancel[i].method, "session/request_permission") == 0) {
            yyjson_mut_val *outc = yyjson_mut_obj(doc);
            yyjson_mut_obj_add_str(doc, outc, "outcome", "cancelled");
            yyjson_mut_obj_add_val(doc, res, "outcome", outc);
        } else {
            yyjson_mut_obj_add_str(doc, res, "action", "cancel");
        }
        yyjson_mut_obj_add_val(doc, root, "result", res);
        size_t len = 0u;
        char *jstr = yyjson_mut_to_str(doc, &len);
        yyjson_mut_doc_free(doc);
        if (jstr) {
            (void)acp_write_line(c, jstr, len);
            free(jstr);
        }
    }
    free(to_cancel);
}

void agy_acp_drain_dispatch(AgyAcpClient *c) {
    if (!c || atomic_load_explicit(&c->closed_flag, memory_order_acquire)) {
        return;
    }
    pthread_mutex_t bmu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t bcv = PTHREAD_COND_INITIALIZER;
    bool bdone = false;

    AcpEventNode *node = (AcpEventNode *)calloc(1u, sizeof(AcpEventNode));
    if (!node) {
        return;
    }
    node->is_barrier = true;
    node->barrier_mu = &bmu;
    node->barrier_cond = &bcv;
    node->barrier_done = &bdone;
    acp_enqueue_node(c, node);

    pthread_mutex_lock(&bmu);
    while (!bdone) {
        (void)pthread_cond_wait(&bcv, &bmu);
    }
    pthread_mutex_unlock(&bmu);
    pthread_cond_destroy(&bcv);
    pthread_mutex_destroy(&bmu);
}

void agy_acp_abort(AgyAcpClient *c) {
    if (!c) {
        return;
    }
    agy_acp_cancel_pending(c, NULL);

    pthread_mutex_lock(&c->write_mu);
    c->stdin_closed = true;
    if (c->stdin_fd >= 0) {
        close(c->stdin_fd);
        c->stdin_fd = -1;
    }
    pthread_mutex_unlock(&c->write_mu);

    atomic_store_explicit(&c->stop, true, memory_order_release);
    acp_wake_reader(c);
}

void agy_acp_close(AgyAcpClient *c) {
    if (!c) {
        return;
    }
    agy_acp_abort(c);

    if (c->pid > 0) {
        bool reaped = false;
        int wstatus = 0;
        for (int i = 0; i < 30; i++) {
            pid_t r = waitpid(c->pid, &wstatus, WNOHANG);
            if (r == c->pid || (r < 0 && errno == ECHILD)) {
                reaped = true;
                break;
            }
            struct timespec ts = { 0, 10000000L };
            (void)nanosleep(&ts, NULL);
        }
        if (!reaped) {
            (void)kill(-c->pid, SIGTERM);
            for (int i = 0; i < 75; i++) {
                pid_t r = waitpid(c->pid, &wstatus, WNOHANG);
                if (r == c->pid || (r < 0 && errno == ECHILD)) {
                    reaped = true;
                    break;
                }
                struct timespec ts = { 0, 10000000L };
                (void)nanosleep(&ts, NULL);
            }
        }
        if (!reaped) {
            (void)kill(-c->pid, SIGKILL);
            while (waitpid(c->pid, &wstatus, 0) < 0 && errno == EINTR) {}
        }
        c->pid = -1;
    }

    if (c->reader_started) {
        (void)pthread_join(c->reader_thread, NULL);
        c->reader_started = false;
    } else {
        /* If reader_thread failed to spawn, wake dispatch_thread so join cannot deadlock */
        pthread_mutex_lock(&c->ev_mu);
        c->ev_closed = true;
        pthread_cond_broadcast(&c->ev_cv);
        pthread_mutex_unlock(&c->ev_mu);
    }
    if (c->dispatch_started) {
        (void)pthread_join(c->dispatch_thread, NULL);
        c->dispatch_started = false;
    }

    if (c->stdout_fd >= 0) {
        close(c->stdout_fd);
        c->stdout_fd = -1;
    }
    if (c->stderr_fd >= 0) {
        close(c->stderr_fd);
        c->stderr_fd = -1;
    }
    if (c->wake_pipe[0] >= 0) {
        close(c->wake_pipe[0]);
        c->wake_pipe[0] = -1;
    }
    if (c->wake_pipe[1] >= 0) {
        close(c->wake_pipe[1]);
        c->wake_pipe[1] = -1;
    }

    AcpEventNode *ev = c->ev_head;
    while (ev) {
        AcpEventNode *nxt = ev->next;
        free(ev->req_id);
        free(ev->params_json);
        free(ev);
        ev = nxt;
    }
    free(c->server_reqs);

    pthread_cond_destroy(&c->ev_cv);
    pthread_mutex_destroy(&c->ev_mu);
    pthread_mutex_destroy(&c->mu);
    pthread_mutex_destroy(&c->write_mu);
    free(c);
}
