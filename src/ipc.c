#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include "codex_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#define IPC_MAX_FRAME_BYTES (256u * 1024u * 1024u)
#define IPC_INIT_TIMEOUT_MS 5000
#define IPC_WAIT_READY_MS 3000
#define IPC_BACKOFF_MIN_MS 500
#define IPC_BACKOFF_MAX_MS 5000

typedef struct IpcVersionEntry {
    const char *method;
    int version;
} IpcVersionEntry;

static const IpcVersionEntry k_ipc_versions[] = {
    {"thread-stream-state-changed", 11},
    {"thread-stream-following-changed", 1},
    {"thread-stream-following-status-requested", 1},
    {"ipc-connection-reset", 1},
    {"thread-read-state-changed", 3},
    {"thread-archived", 2},
    {"thread-unarchived", 1},
    {"thread-owner-discovery", 1},
    {"thread-follower-start-turn", 2},
    {"thread-follower-load-complete-history", 1},
    {"thread-follower-compact-thread", 1},
    {"thread-follower-steer-turn", 1},
    {"thread-follower-interrupt-turn", 4},
    {"thread-follower-update-thread-settings", 2},
    {"thread-follower-update-daybreak", 1},
    {"thread-follower-edit-last-user-turn", 2},
    {"thread-follower-command-approval-decision", 1},
    {"thread-follower-file-approval-decision", 1},
    {"thread-follower-permissions-request-approval-response", 1},
    {"thread-follower-submit-user-input", 1},
    {"thread-follower-submit-mcp-server-elicitation-response", 1},
    {"thread-follower-set-queued-follow-ups-state", 1},
    {"thread-follower-remove-queued-message", 1},
    {"thread-follower-clear-queued-messages", 1},
    {"thread-queued-followups-changed", 2},
};

typedef struct IpcPending {
    char request_id[64];
    pthread_cond_t cond;
    bool done;
    bool closed;
    bool linked;
    yyjson_doc *resp_doc;
    struct IpcPending *next;
} IpcPending;

struct IpcClient {
    char sock_path[512];
    IpcBroadcastFn on_broadcast;
    IpcResetFn on_reset;
    void *cb_ctx;
    Hub *hub;

    int wake_pipe[2];
#ifdef _WIN32
    HANDLE win_pipe;
    HANDLE win_wake_event;
#endif
    atomic_bool connected_flag;

    pthread_mutex_t write_mu;
    pthread_mutex_t mu;
    pthread_cond_t ready_cond;

    int sock_fd;
    char client_id[128];
    bool ready;
    bool running;
    bool stop_requested;
    pthread_t thread;

    IpcPending *pending_head;
};

static void timespec_from_now_ms(struct timespec *ts, int64_t delta_ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    if (delta_ms <= 0) {
        return;
    }
    int64_t add_sec = delta_ms / 1000;
    int64_t add_nsec = (delta_ms % 1000) * 1000000LL;
    ts->tv_sec += (time_t)add_sec;
    ts->tv_nsec += (long)add_nsec;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

static void put_le32(uint8_t out[4], uint32_t v) {
    out[0] = (uint8_t)(v & 0xffu);
    out[1] = (uint8_t)((v >> 8) & 0xffu);
    out[2] = (uint8_t)((v >> 16) & 0xffu);
    out[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t get_le32(const uint8_t in[4]) {
    return ((uint32_t)in[0]) |
           ((uint32_t)in[1] << 8) |
           ((uint32_t)in[2] << 16) |
           ((uint32_t)in[3] << 24);
}

#ifndef _WIN32
static bool set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD);
    if (flags < 0) {
        return false;
    }
    return fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

static bool set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        return false;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}
#endif

static void wake_pipe_signal(IpcClient *ipc) {
#ifdef _WIN32
    if (ipc->win_wake_event != NULL) {
        (void)SetEvent(ipc->win_wake_event);
    }
#else
    if (ipc->wake_pipe[1] >= 0) {
        uint8_t b = 1;
        ssize_t wr = write(ipc->wake_pipe[1], &b, 1);
        (void)wr;
    }
#endif
}

static bool sleep_interruptible_ms(IpcClient *ipc, int ms) {
#ifdef _WIN32
    if (ipc->win_wake_event != NULL) {
        DWORD wait_ms = (ms < 0) ? INFINITE : (DWORD)ms;
        DWORD wr = WaitForSingleObject(ipc->win_wake_event, wait_ms);
        if (wr == WAIT_OBJECT_0) {
            return false;
        }
    }
    pthread_mutex_lock(&ipc->mu);
    bool stop = ipc->stop_requested;
    pthread_mutex_unlock(&ipc->mu);
    return !stop;
#else
    struct pollfd pfd;
    pfd.fd = ipc->wake_pipe[0];
    pfd.events = POLLIN;
    pfd.revents = 0;
    int rc = poll(&pfd, 1, ms);
    if (rc > 0) {
        return false;
    }
    pthread_mutex_lock(&ipc->mu);
    bool stop = ipc->stop_requested;
    pthread_mutex_unlock(&ipc->mu);
    return !stop;
#endif
}

int ipc_method_version(const char *method) {
    if (!method) {
        return 0;
    }
    size_t count = sizeof(k_ipc_versions) / sizeof(k_ipc_versions[0]);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(k_ipc_versions[i].method, method) == 0) {
            return k_ipc_versions[i].version;
        }
    }
    return 0;
}

void ipc_response_free(IpcResponse *resp) {
    if (!resp) {
        return;
    }
    if (resp->doc) {
        yyjson_doc_free(resp->doc);
    }
    memset(resp, 0, sizeof(*resp));
}

#ifdef _WIN32
static RelayStatus win_pipe_write_all(IpcClient *ipc, HANDLE h, const uint8_t *buf, size_t len) {
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!ev) {
        return STATUS_ERR_IO;
    }
    size_t off = 0;
    RelayStatus st = STATUS_OK;
    while (off < len) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ov.hEvent = ev;
        (void)ResetEvent(ev);
        DWORD chunk = (len - off > 65536u) ? 65536u : (DWORD)(len - off);
        DWORD written = 0;
        BOOL ok = WriteFile(h, buf + off, chunk, &written, &ov);
        if (!ok) {
            DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                st = STATUS_ERR_IO;
                break;
            }
            HANDLE handles[2] = { ev, ipc->win_wake_event };
            DWORD wcount = ipc->win_wake_event ? 2u : 1u;
            DWORD wr = WaitForMultipleObjects(wcount, handles, FALSE, 5000u);
            if (wr != WAIT_OBJECT_0) {
                (void)CancelIoEx(h, &ov);
                (void)GetOverlappedResult(h, &ov, &written, TRUE);
                st = (wr == WAIT_TIMEOUT) ? STATUS_ERR_TIMEOUT : STATUS_ERR_IO;
                break;
            }
            if (!GetOverlappedResult(h, &ov, &written, FALSE)) {
                st = STATUS_ERR_IO;
                break;
            }
        }
        if (written == 0) {
            st = STATUS_ERR_IO;
            break;
        }
        off += (size_t)written;
    }
    CloseHandle(ev);
    return st;
}
#else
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
#endif

static RelayStatus ipc_write_doc(IpcClient *ipc, yyjson_mut_doc *doc) {
    size_t json_len = 0;
    char *json = yyjson_mut_to_str(doc, &json_len);
    if (!json || json_len == 0 || json_len > IPC_MAX_FRAME_BYTES) {
        free(json);
        return STATUS_ERR_NOMEM;
    }

    uint8_t hdr[4];
    put_le32(hdr, (uint32_t)json_len);

    pthread_mutex_lock(&ipc->write_mu);
    pthread_mutex_lock(&ipc->mu);
#ifdef _WIN32
    HANDLE h = ipc->win_pipe;
#else
    int fd = ipc->sock_fd;
#endif
    bool stopping = ipc->stop_requested;
    pthread_mutex_unlock(&ipc->mu);

    RelayStatus st = STATUS_ERR_IO;
#ifdef _WIN32
    if (h != INVALID_HANDLE_VALUE && !stopping) {
        st = win_pipe_write_all(ipc, h, hdr, sizeof(hdr));
        if (st == STATUS_OK) {
            st = win_pipe_write_all(ipc, h, (const uint8_t *)json, json_len);
        }
    }
#else
    if (fd >= 0 && !stopping) {
        st = write_all_fd(fd, hdr, sizeof(hdr));
        if (st == STATUS_OK) {
            st = write_all_fd(fd, (const uint8_t *)json, json_len);
        }
    }
#endif
    pthread_mutex_unlock(&ipc->write_mu);
    free(json);
    return st;
}

static RelayStatus ipc_read_exact(IpcClient *ipc,
                               int fd,
                               uint8_t *buf,
                               size_t len,
                               int64_t deadline_ms) {
#ifdef _WIN32
    (void)fd;
    pthread_mutex_lock(&ipc->mu);
    HANDLE h = ipc->win_pipe;
    pthread_mutex_unlock(&ipc->mu);
    if (h == INVALID_HANDLE_VALUE) {
        return STATUS_ERR_IO;
    }
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!ev) {
        return STATUS_ERR_IO;
    }
    size_t off = 0;
    RelayStatus st = STATUS_OK;
    while (off < len) {
        DWORD wait_ms = INFINITE;
        if (deadline_ms > 0) {
            int64_t now = (int64_t)monotonic_ms();
            if (now >= deadline_ms) {
                st = STATUS_ERR_TIMEOUT;
                break;
            }
            int64_t rem = deadline_ms - now;
            wait_ms = (rem > 60000) ? 60000u : (DWORD)rem;
        }
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ov.hEvent = ev;
        (void)ResetEvent(ev);
        DWORD chunk = (len - off > 65536u) ? 65536u : (DWORD)(len - off);
        DWORD got = 0;
        BOOL ok = ReadFile(h, buf + off, chunk, &got, &ov);
        if (!ok) {
            DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                st = STATUS_ERR_IO;
                break;
            }
            HANDLE handles[2] = { ev, ipc->win_wake_event };
            DWORD wcount = ipc->win_wake_event ? 2u : 1u;
            DWORD wr = WaitForMultipleObjects(wcount, handles, FALSE, wait_ms);
            if (wr != WAIT_OBJECT_0) {
                (void)CancelIoEx(h, &ov);
                (void)GetOverlappedResult(h, &ov, &got, TRUE);
                st = (wr == WAIT_TIMEOUT) ? STATUS_ERR_TIMEOUT : STATUS_ERR_IO;
                break;
            }
            if (!GetOverlappedResult(h, &ov, &got, FALSE)) {
                st = STATUS_ERR_IO;
                break;
            }
        }
        if (got == 0) {
            st = STATUS_ERR_IO;
            break;
        }
        off += (size_t)got;
    }
    CloseHandle(ev);
    return st;
#else
    size_t off = 0;
    while (off < len) {
        int timeout_ms = -1;
        if (deadline_ms > 0) {
            int64_t now = (int64_t)monotonic_ms();
            if (now >= deadline_ms) {
                return STATUS_ERR_TIMEOUT;
            }
            int64_t rem = deadline_ms - now;
            timeout_ms = (rem > 60000) ? 60000 : (int)rem;
        }

        struct pollfd pfds[2];
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = ipc->wake_pipe[0];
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
            ssize_t n = read(fd, buf + off, len - off);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN) {
                    continue;
                }
                return STATUS_ERR_IO;
            }
            if (n == 0) {
                return STATUS_ERR_IO;
            }
            off += (size_t)n;
        }
    }
    return STATUS_OK;
#endif
}

static RelayStatus ipc_read_frame(IpcClient *ipc,
                               int fd,
                               int64_t deadline_ms,
                               yyjson_doc **out_doc) {
    *out_doc = NULL;
    uint8_t hdr[4];
    RelayStatus st = ipc_read_exact(ipc, fd, hdr, sizeof(hdr), deadline_ms);
    if (st != STATUS_OK) {
        return st;
    }
    uint32_t body_len = get_le32(hdr);
    if (body_len == 0 || body_len > IPC_MAX_FRAME_BYTES) {
        /* Stream framing is corrupted; disconnect and reconnect cleanly. */
        return STATUS_ERR_IO;
    }
    char *body = (char *)malloc((size_t)body_len + 1);
    if (!body) {
        return STATUS_ERR_NOMEM;
    }
    st = ipc_read_exact(ipc, fd, (uint8_t *)body, (size_t)body_len, deadline_ms);
    if (st != STATUS_OK) {
        free(body);
        return st;
    }
    body[body_len] = '\0';
    yyjson_doc *doc = yyjson_read(body, (size_t)body_len, 0);
    free(body);
    if (!doc) {
        return STATUS_ERR_PROTO;
    }
    *out_doc = doc;
    return STATUS_OK;
}

static void ipc_reply_discovery_false(IpcClient *ipc, const char *req_id) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "client-discovery-response");
    if (req_id && req_id[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, root, "requestId", req_id);
    }
    yyjson_mut_val *resp = yyjson_mut_obj_add_obj(doc, root, "response");
    yyjson_mut_obj_add_bool(doc, resp, "canHandle", false);
    (void)ipc_write_doc(ipc, doc);
    yyjson_mut_doc_free(doc);
}

static void ipc_reply_no_handler(IpcClient *ipc, const char *req_id) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "response");
    if (req_id && req_id[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, root, "requestId", req_id);
    }
    yyjson_mut_obj_add_str(doc, root, "resultType", "error");
    yyjson_mut_obj_add_str(doc, root, "error", "no-handler-for-request");
    (void)ipc_write_doc(ipc, doc);
    yyjson_mut_doc_free(doc);
}

#ifdef _WIN32
static HANDLE ipc_dial_named_pipe(const char *path) {
    if (!path || strncmp(path, "\\\\.\\pipe\\", 9) != 0) {
        return INVALID_HANDLE_VALUE;
    }
    HANDLE h = CreateFileA(
        path,
        GENERIC_READ | GENERIC_WRITE,
        0,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED,
        NULL
    );
    return h;
}
#else
static int ipc_dial_unix(const char *path) {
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
}
#endif

static void ipc_fail_all_pending_locked(IpcClient *ipc) {
    IpcPending *cur = ipc->pending_head;
    ipc->pending_head = NULL;
    while (cur) {
        IpcPending *next = cur->next;
        cur->next = NULL;
        cur->linked = false;
        cur->closed = true;
        pthread_cond_signal(&cur->cond);
        cur = next;
    }
}

static bool ipc_deliver_response(IpcClient *ipc, const char *req_id, yyjson_doc *doc) {
    if (!req_id || req_id[0] == '\0') {
        return false;
    }
    pthread_mutex_lock(&ipc->mu);
    IpcPending **pp = &ipc->pending_head;
    IpcPending *found = NULL;
    while (*pp) {
        if (strcmp((*pp)->request_id, req_id) == 0) {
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
    pthread_mutex_unlock(&ipc->mu);
    return found != NULL;
}

static void ipc_run_session(IpcClient *ipc, bool *out_ever_connected) {
#ifdef _WIN32
    HANDLE hpipe = ipc_dial_named_pipe(ipc->sock_path);
    if (hpipe == INVALID_HANDLE_VALUE) {
        return;
    }
    int fd = -1;

    pthread_mutex_lock(&ipc->write_mu);
    pthread_mutex_lock(&ipc->mu);
    if (ipc->stop_requested) {
        pthread_mutex_unlock(&ipc->mu);
        pthread_mutex_unlock(&ipc->write_mu);
        CloseHandle(hpipe);
        return;
    }
    ipc->win_pipe = hpipe;
    pthread_mutex_unlock(&ipc->mu);
    pthread_mutex_unlock(&ipc->write_mu);
#else
    int fd = ipc_dial_unix(ipc->sock_path);
    if (fd < 0) {
        return;
    }

    pthread_mutex_lock(&ipc->write_mu);
    pthread_mutex_lock(&ipc->mu);
    if (ipc->stop_requested) {
        pthread_mutex_unlock(&ipc->mu);
        pthread_mutex_unlock(&ipc->write_mu);
        close(fd);
        return;
    }
    ipc->sock_fd = fd;
    pthread_mutex_unlock(&ipc->mu);
    pthread_mutex_unlock(&ipc->write_mu);
#endif

    char init_id[37];
    random_uuid(init_id);

    yyjson_mut_doc *init_doc = yyjson_mut_doc_new(NULL);
    if (init_doc) {
        yyjson_mut_val *root = yyjson_mut_obj(init_doc);
        yyjson_mut_doc_set_root(init_doc, root);
        yyjson_mut_obj_add_str(init_doc, root, "type", "request");
        yyjson_mut_obj_add_strcpy(init_doc, root, "requestId", init_id);
        yyjson_mut_obj_add_int(init_doc, root, "version", 0);
        yyjson_mut_obj_add_str(init_doc, root, "method", "initialize");
        yyjson_mut_val *params = yyjson_mut_obj_add_obj(init_doc, root, "params");
        yyjson_mut_obj_add_str(init_doc, params, "clientType", "fastcontrol");
        RelayStatus wr = ipc_write_doc(ipc, init_doc);
        yyjson_mut_doc_free(init_doc);
        if (wr != STATUS_OK) {
            goto cleanup;
        }
    } else {
        goto cleanup;
    }

    int64_t init_deadline = (int64_t)monotonic_ms() + IPC_INIT_TIMEOUT_MS;
    bool initialized = false;

    while (!initialized) {
        yyjson_doc *doc = NULL;
        RelayStatus st = ipc_read_frame(ipc, fd, init_deadline, &doc);
        if (st == STATUS_ERR_PROTO) {
            continue;
        }
        if (st != STATUS_OK) {
            goto cleanup;
        }
        yyjson_val *root = yyjson_doc_get_root(doc);
        yyjson_val *tv = root ? yyjson_obj_get(root, "type") : NULL;
        const char *ftype = (tv && yyjson_is_str(tv)) ? yyjson_get_str(tv) : "";
        yyjson_val *ridv = root ? yyjson_obj_get(root, "requestId") : NULL;
        const char *rid = (ridv && yyjson_is_str(ridv)) ? yyjson_get_str(ridv) : "";

        if (strcmp(ftype, "response") == 0 && strcmp(rid, init_id) == 0) {
            yyjson_val *rtv = yyjson_obj_get(root, "resultType");
            const char *rt = (rtv && yyjson_is_str(rtv)) ? yyjson_get_str(rtv) : "";
            if (strcmp(rt, "success") != 0) {
                yyjson_doc_free(doc);
                goto cleanup;
            }
            yyjson_val *res = yyjson_obj_get(root, "result");
            yyjson_val *cidv = (res && yyjson_is_obj(res)) ? yyjson_obj_get(res, "clientId") : NULL;
            const char *cid = (cidv && yyjson_is_str(cidv)) ? yyjson_get_str(cidv) : "";

            pthread_mutex_lock(&ipc->mu);
            snprintf(ipc->client_id, sizeof(ipc->client_id), "%s", cid);
            ipc->ready = true;
            atomic_store(&ipc->connected_flag, ipc->client_id[0] != '\0');
            pthread_cond_broadcast(&ipc->ready_cond);
            pthread_mutex_unlock(&ipc->mu);

            initialized = true;
            *out_ever_connected = true;
            yyjson_doc_free(doc);
        } else if (strcmp(ftype, "client-discovery-request") == 0) {
            ipc_reply_discovery_false(ipc, rid);
            yyjson_doc_free(doc);
        } else if (strcmp(ftype, "request") == 0) {
            ipc_reply_no_handler(ipc, rid);
            yyjson_doc_free(doc);
        } else {
            yyjson_doc_free(doc);
        }
    }

    for (;;) {
        yyjson_doc *doc = NULL;
        RelayStatus st = ipc_read_frame(ipc, fd, 0, &doc);
        if (st == STATUS_ERR_PROTO) {
            continue;
        }
        if (st != STATUS_OK) {
            break;
        }
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (!root || !yyjson_is_obj(root)) {
            yyjson_doc_free(doc);
            continue;
        }
        yyjson_val *tv = yyjson_obj_get(root, "type");
        const char *ftype = (tv && yyjson_is_str(tv)) ? yyjson_get_str(tv) : "";
        yyjson_val *ridv = yyjson_obj_get(root, "requestId");
        const char *rid = (ridv && yyjson_is_str(ridv)) ? yyjson_get_str(ridv) : "";

        if (strcmp(ftype, "response") == 0) {
            if (!ipc_deliver_response(ipc, rid, doc)) {
                yyjson_doc_free(doc);
            }
        } else if (strcmp(ftype, "broadcast") == 0) {
            if (ipc->on_broadcast) {
                yyjson_val *mv = yyjson_obj_get(root, "method");
                yyjson_val *sv = yyjson_obj_get(root, "sourceClientId");
                yyjson_val *pv = yyjson_obj_get(root, "params");
                const char *method = (mv && yyjson_is_str(mv)) ? yyjson_get_str(mv) : "";
                const char *src_id = (sv && yyjson_is_str(sv)) ? yyjson_get_str(sv) : "";
                ipc->on_broadcast(ipc->cb_ctx, method, src_id, pv);
            }
            yyjson_doc_free(doc);
        } else if (strcmp(ftype, "client-discovery-request") == 0) {
            ipc_reply_discovery_false(ipc, rid);
            yyjson_doc_free(doc);
        } else if (strcmp(ftype, "request") == 0) {
            ipc_reply_no_handler(ipc, rid);
            yyjson_doc_free(doc);
        } else {
            yyjson_doc_free(doc);
        }
    }

cleanup:
    pthread_mutex_lock(&ipc->write_mu);
    pthread_mutex_lock(&ipc->mu);
#ifdef _WIN32
    HANDLE close_h = ipc->win_pipe;
    ipc->win_pipe = INVALID_HANDLE_VALUE;
#else
    int close_fd = ipc->sock_fd;
    ipc->sock_fd = -1;
#endif
    ipc->ready = false;
    ipc->client_id[0] = '\0';
    atomic_store(&ipc->connected_flag, false);
    ipc_fail_all_pending_locked(ipc);
    pthread_cond_broadcast(&ipc->ready_cond);
    pthread_mutex_unlock(&ipc->mu);
#ifdef _WIN32
    if (close_h != INVALID_HANDLE_VALUE) {
        CloseHandle(close_h);
    }
#else
    if (close_fd >= 0) {
        close(close_fd);
    }
#endif
    pthread_mutex_unlock(&ipc->write_mu);
}

static void *ipc_thread_main(void *arg) {
    IpcClient *ipc = (IpcClient *)arg;
    int backoff_ms = IPC_BACKOFF_MIN_MS;

    for (;;) {
        pthread_mutex_lock(&ipc->mu);
        bool stop = ipc->stop_requested;
        pthread_mutex_unlock(&ipc->mu);
        if (stop) {
            break;
        }

        bool connected_once = false;
        ipc_run_session(ipc, &connected_once);
        if (connected_once) {
            backoff_ms = IPC_BACKOFF_MIN_MS;
        }

        pthread_mutex_lock(&ipc->mu);
        stop = ipc->stop_requested;
        pthread_mutex_unlock(&ipc->mu);
        if (stop) {
            break;
        }

        if (connected_once && ipc->on_reset) {
            ipc->on_reset(ipc->cb_ctx);
        }

        /* When Codex Desktop IPC is not running and Hub is dormant, sleep on ActivityGate (0.0% CPU). */
        if (!connected_once && ipc->hub && !hub_is_active(ipc->hub)) {
            while (!hub_is_active(ipc->hub)) {
                pthread_mutex_lock(&ipc->mu);
                bool st_now = ipc->stop_requested;
                pthread_mutex_unlock(&ipc->mu);
                if (st_now || hub_stopping(ipc->hub)) {
                    return NULL;
                }
                (void)hub_wait_active(ipc->hub, -1);
                pthread_mutex_lock(&ipc->mu);
                st_now = ipc->stop_requested;
                pthread_mutex_unlock(&ipc->mu);
                if (st_now || hub_stopping(ipc->hub)) {
                    return NULL;
                }
            }
            backoff_ms = IPC_BACKOFF_MIN_MS;
            continue;
        }

        if (!sleep_interruptible_ms(ipc, backoff_ms)) {
            break;
        }
        if (backoff_ms < IPC_BACKOFF_MAX_MS) {
            backoff_ms *= 2;
            if (backoff_ms > IPC_BACKOFF_MAX_MS) {
                backoff_ms = IPC_BACKOFF_MAX_MS;
            }
        }
    }
    return NULL;
}

IpcClient *ipc_create(const char *sock_path,
                           IpcBroadcastFn on_broadcast,
                           IpcResetFn on_reset,
                           void *cb_ctx) {
    IpcClient *ipc = (IpcClient *)calloc(1, sizeof(IpcClient));
    if (!ipc) {
        return NULL;
    }
    if (sock_path && sock_path[0] != '\0') {
        snprintf(ipc->sock_path, sizeof(ipc->sock_path), "%s", sock_path);
    }
    ipc->on_broadcast = on_broadcast;
    ipc->on_reset = on_reset;
    ipc->cb_ctx = cb_ctx;
    ipc->sock_fd = -1;
    ipc->wake_pipe[0] = -1;
    ipc->wake_pipe[1] = -1;
#ifdef _WIN32
    ipc->win_pipe = INVALID_HANDLE_VALUE;
    ipc->win_wake_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!ipc->win_wake_event) {
        free(ipc);
        return NULL;
    }
#endif
    atomic_init(&ipc->connected_flag, false);

#ifndef _WIN32
    if (pipe(ipc->wake_pipe) != 0) {
        free(ipc);
        return NULL;
    }
    (void)set_cloexec(ipc->wake_pipe[0]);
    (void)set_cloexec(ipc->wake_pipe[1]);
    (void)set_nonblock(ipc->wake_pipe[0]);
    (void)set_nonblock(ipc->wake_pipe[1]);
#endif

    pthread_mutex_init(&ipc->write_mu, NULL);
    pthread_mutex_init(&ipc->mu, NULL);
    pthread_cond_init(&ipc->ready_cond, NULL);
    return ipc;
}

void ipc_set_hub(IpcClient *ipc, Hub *hub) {
    if (!ipc) {
        return;
    }
    pthread_mutex_lock(&ipc->mu);
    ipc->hub = hub;
    pthread_mutex_unlock(&ipc->mu);
}

void ipc_start(IpcClient *ipc) {
    if (!ipc) {
        return;
    }
    pthread_mutex_lock(&ipc->mu);
    if (ipc->running) {
        pthread_mutex_unlock(&ipc->mu);
        return;
    }
    ipc->stop_requested = false;
#ifdef _WIN32
    if (ipc->win_wake_event != NULL) {
        (void)ResetEvent(ipc->win_wake_event);
    }
#endif
    ipc->running = true;
    if (pthread_create(&ipc->thread, NULL, ipc_thread_main, ipc) != 0) {
        ipc->running = false;
    }
    pthread_mutex_unlock(&ipc->mu);
}

void ipc_stop(IpcClient *ipc) {
    if (!ipc) {
        return;
    }
    pthread_mutex_lock(&ipc->mu);
    bool was_running = ipc->running;
    ipc->stop_requested = true;
#ifdef _WIN32
    if (ipc->win_pipe != INVALID_HANDLE_VALUE) {
        (void)CancelIoEx(ipc->win_pipe, NULL);
    }
#else
    int fd = ipc->sock_fd;
    if (fd >= 0) {
        (void)shutdown(fd, SHUT_RDWR);
    }
#endif
    ipc_fail_all_pending_locked(ipc);
    pthread_cond_broadcast(&ipc->ready_cond);
    pthread_mutex_unlock(&ipc->mu);

    wake_pipe_signal(ipc);
    if (ipc->hub) {
        hub_wake_waiters(ipc->hub);
    }

    if (was_running) {
        pthread_join(ipc->thread, NULL);
        pthread_mutex_lock(&ipc->mu);
        ipc->running = false;
        pthread_mutex_unlock(&ipc->mu);
    }
}

void ipc_destroy(IpcClient *ipc) {
    if (!ipc) {
        return;
    }
    ipc_stop(ipc);
#ifdef _WIN32
    if (ipc->win_wake_event != NULL) {
        CloseHandle(ipc->win_wake_event);
        ipc->win_wake_event = NULL;
    }
#else
    if (ipc->wake_pipe[0] >= 0) {
        close(ipc->wake_pipe[0]);
    }
    if (ipc->wake_pipe[1] >= 0) {
        close(ipc->wake_pipe[1]);
    }
#endif
    pthread_cond_destroy(&ipc->ready_cond);
    pthread_mutex_destroy(&ipc->mu);
    pthread_mutex_destroy(&ipc->write_mu);
    free(ipc);
}

bool ipc_connected(const IpcClient *ipc) {
    if (!ipc) {
        return false;
    }
    return atomic_load(&ipc->connected_flag);
}

bool ipc_client_id(const IpcClient *ipc, char *out, size_t cap) {
    if (!ipc || !out || cap == 0) {
        return false;
    }
    IpcClient *mut_ipc = (IpcClient *)ipc;
    pthread_mutex_lock(&mut_ipc->mu);
    bool has_id = mut_ipc->client_id[0] != '\0';
    if (has_id) {
        snprintf(out, cap, "%s", mut_ipc->client_id);
    } else {
        out[0] = '\0';
    }
    pthread_mutex_unlock(&mut_ipc->mu);
    return has_id;
}

static RelayStatus ipc_wait_ready(IpcClient *ipc, int timeout_ms, char *out_id, size_t id_cap) {
    struct timespec deadline;
    timespec_from_now_ms(&deadline, timeout_ms);

    pthread_mutex_lock(&ipc->mu);
    while (!ipc->ready && !ipc->stop_requested) {
        int rc = pthread_cond_timedwait(&ipc->ready_cond, &ipc->mu, &deadline);
        if (rc == ETIMEDOUT) {
            break;
        }
    }
    if (ipc->stop_requested || !ipc->ready) {
        pthread_mutex_unlock(&ipc->mu);
        return STATUS_ERR_TIMEOUT;
    }
    snprintf(out_id, id_cap, "%s", ipc->client_id);
    pthread_mutex_unlock(&ipc->mu);
    return STATUS_OK;
}

RelayStatus ipc_request(IpcClient *ipc,
                        const char *method,
                        yyjson_mut_val *params_val,
                        const char *target_client_id,
                        int timeout_ms,
                        int version_override,
                        IpcResponse *out_resp) {
    if (!ipc || !method || !out_resp) {
        return STATUS_ERR_INVALID;
    }
    memset(out_resp, 0, sizeof(*out_resp));

    char src_id[128];
    if (ipc_wait_ready(ipc, IPC_WAIT_READY_MS, src_id, sizeof(src_id)) != STATUS_OK) {
        snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "%s", "desktop app IPC not connected");
        return STATUS_ERR_IO;
    }

    int ver = (version_override >= 0) ? version_override : ipc_method_version(method);
    if (timeout_ms <= 0) {
        timeout_ms = 15000;
    }

    IpcPending pending;
    memset(&pending, 0, sizeof(pending));
    random_uuid(pending.request_id);
    pthread_cond_init(&pending.cond, NULL);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        pthread_cond_destroy(&pending.cond);
        return STATUS_ERR_NOMEM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "request");
    yyjson_mut_obj_add_strcpy(doc, root, "requestId", pending.request_id);
    yyjson_mut_obj_add_strcpy(doc, root, "sourceClientId", src_id);
    yyjson_mut_obj_add_int(doc, root, "version", ver);
    yyjson_mut_obj_add_strcpy(doc, root, "method", method);
    if (params_val) {
        yyjson_mut_val *pcopy = yyjson_mut_val_mut_copy(doc, params_val);
        if (pcopy) {
            yyjson_mut_obj_add_val(doc, root, "params", pcopy);
        }
    }
    if (target_client_id && target_client_id[0] != '\0') {
        yyjson_mut_obj_add_strcpy(doc, root, "targetClientId", target_client_id);
    }
    yyjson_mut_obj_add_int(doc, root, "timeoutMs", timeout_ms);

    pthread_mutex_lock(&ipc->mu);
    if (ipc->stop_requested || !ipc->ready) {
        pthread_mutex_unlock(&ipc->mu);
        yyjson_mut_doc_free(doc);
        pthread_cond_destroy(&pending.cond);
        snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "%s", "desktop app IPC not connected");
        return STATUS_ERR_IO;
    }
    pending.next = ipc->pending_head;
    pending.linked = true;
    ipc->pending_head = &pending;
    pthread_mutex_unlock(&ipc->mu);

    RelayStatus wst = ipc_write_doc(ipc, doc);
    yyjson_mut_doc_free(doc);
    if (wst != STATUS_OK) {
        pthread_mutex_lock(&ipc->mu);
        if (pending.linked) {
            IpcPending **pp = &ipc->pending_head;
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
        yyjson_doc *late_doc = pending.resp_doc;
        pending.resp_doc = NULL;
        pthread_mutex_unlock(&ipc->mu);
        if (late_doc) {
            yyjson_doc_free(late_doc);
        }
        pthread_cond_destroy(&pending.cond);
        snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "%s: write failed", method);
        return STATUS_ERR_IO;
    }

    struct timespec deadline;
    timespec_from_now_ms(&deadline, timeout_ms);

    pthread_mutex_lock(&ipc->mu);
    while (!pending.done && !pending.closed && !ipc->stop_requested) {
        int rc = pthread_cond_timedwait(&pending.cond, &ipc->mu, &deadline);
        if (rc == ETIMEDOUT) {
            break;
        }
    }
    if (pending.linked) {
        IpcPending **pp = &ipc->pending_head;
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
    bool got_resp = pending.done && pending.resp_doc != NULL;
    bool was_closed = pending.closed || ipc->stop_requested;
    yyjson_doc *rdoc = pending.resp_doc;
    pending.resp_doc = NULL;
    pthread_mutex_unlock(&ipc->mu);
    pthread_cond_destroy(&pending.cond);

    if (!got_resp) {
        if (rdoc) {
            yyjson_doc_free(rdoc);
        }
        if (was_closed) {
            snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "%s", "connection closed");
            return STATUS_ERR_IO;
        }
        snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "%s: timeout", method);
        return STATUS_ERR_TIMEOUT;
    }

    out_resp->doc = rdoc;
    yyjson_val *rroot = yyjson_doc_get_root(rdoc);
    yyjson_val *rtv = rroot ? yyjson_obj_get(rroot, "resultType") : NULL;
    const char *rt = (rtv && yyjson_is_str(rtv)) ? yyjson_get_str(rtv) : "";
    yyjson_val *hbv = rroot ? yyjson_obj_get(rroot, "handledByClientId") : NULL;
    if (hbv && yyjson_is_str(hbv)) {
        snprintf(out_resp->handled_by, sizeof(out_resp->handled_by), "%s", yyjson_get_str(hbv));
    }
    out_resp->result = rroot ? yyjson_obj_get(rroot, "result") : NULL;

    if (strcmp(rt, "success") != 0) {
        yyjson_val *ev = rroot ? yyjson_obj_get(rroot, "error") : NULL;
        char raw_msg[512];
        if (ev && yyjson_is_str(ev)) {
            snprintf(raw_msg, sizeof(raw_msg), "%s: %s", method, yyjson_get_str(ev));
        } else if (ev) {
            char *raw_err = yyjson_val_write(ev, 0, NULL);
            if (raw_err) {
                snprintf(raw_msg, sizeof(raw_msg), "%s: %s", method, raw_err);
                free(raw_err);
            } else {
                snprintf(raw_msg, sizeof(raw_msg), "%s: error", method);
            }
        } else {
            snprintf(raw_msg, sizeof(raw_msg), "%s: error", method);
        }
        char *clean = utf8_sanitize(raw_msg, strlen(raw_msg), NULL);
        snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "%s", clean ? clean : raw_msg);
        free(clean);
        out_resp->ok = false;
        return STATUS_ERR_PROTO;
    }

    out_resp->ok = true;
    return STATUS_OK;
}

RelayStatus ipc_broadcast(IpcClient *ipc,
                          const char *method,
                          yyjson_mut_val *params_val,
                          const char *const *targets,
                          size_t target_count) {
    if (!ipc || !method) {
        return STATUS_ERR_INVALID;
    }
    char src_id[128];
    if (ipc_wait_ready(ipc, IPC_WAIT_READY_MS, src_id, sizeof(src_id)) != STATUS_OK) {
        return STATUS_ERR_IO;
    }

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return STATUS_ERR_NOMEM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "broadcast");
    yyjson_mut_obj_add_strcpy(doc, root, "method", method);
    yyjson_mut_obj_add_strcpy(doc, root, "sourceClientId", src_id);
    if (targets && target_count > 0) {
        yyjson_mut_val *tarr = yyjson_mut_obj_add_arr(doc, root, "targetClientIds");
        for (size_t i = 0; i < target_count; i++) {
            if (targets[i]) {
                yyjson_mut_arr_add_strcpy(doc, tarr, targets[i]);
            }
        }
    }
    if (params_val) {
        yyjson_mut_val *pcopy = yyjson_mut_val_mut_copy(doc, params_val);
        if (pcopy) {
            yyjson_mut_obj_add_val(doc, root, "params", pcopy);
        }
    }
    yyjson_mut_obj_add_int(doc, root, "version", ipc_method_version(method));

    RelayStatus st = ipc_write_doc(ipc, doc);
    yyjson_mut_doc_free(doc);
    return st;
}
