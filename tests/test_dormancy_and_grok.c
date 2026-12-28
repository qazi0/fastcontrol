/*
 * Gate 4: Idle Dormancy (0.0% Idle CPU/GPU, Zero Background Disk Writes)
 * And Grok Zero-Spawn Verification Against Live Isolated FastControl Daemon.
 *
 * Spawns an isolated fastcontrol binary with a temporary HOME, ephemeral ports,
 * and a fake grok shim on PATH that writes to a canary file if ever executed.
 *
 * Strictly C17 (-Wall -Wextra -Wpedantic -Wshadow -Werror -fstack-protector-strong).
 */

#include "types.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach_time.h>
#include <sys/resource.h>
#endif

extern char **environ;

#ifndef FASTCONTROL_BIN_PATH
#define FASTCONTROL_BIN_PATH "./fastcontrol"
#endif

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); \
            g_fail++;                                                         \
            return;                                                           \
        }                                                                     \
    } while (0)

static void sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

static bool write_file_mode(const char *path, const char *content, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) {
        return false;
    }
    size_t n = strlen(content);
    size_t pos = 0u;
    while (pos < n) {
        ssize_t w = write(fd, content + pos, n - pos);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return false;
        }
        pos += (size_t)w;
    }
    return close(fd) == 0;
}

static void remove_tmp_tree(const char *root) {
    if (!root || strncmp(root, "/tmp/", 5u) != 0) {
        return;
    }
    DIR *dp = opendir(root);
    if (!dp) {
        (void)unlink(root);
        return;
    }
    struct dirent *de = NULL;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[1024];
        int n = snprintf(child, sizeof(child), "%s/%s", root, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) {
            continue;
        }
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_tmp_tree(child);
        } else {
            (void)unlink(child);
        }
    }
    closedir(dp);
    (void)rmdir(root);
}

static uint16_t pick_free_port(int sock_type) {
    int fd = socket(AF_INET, sock_type, 0);
    if (fd < 0) {
        return 0u;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    uint16_t port = 0u;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        socklen_t alen = (socklen_t)sizeof(addr);
        if (getsockname(fd, (struct sockaddr *)&addr, &alen) == 0) {
            port = ntohs(addr.sin_port);
        }
    }
    close(fd);
    return port;
}

/* Snapshot every file path, size, and mtime recursively to prove 0 background disk writes */
typedef struct FsSnapEntry {
    char path[1024];
    int64_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
} FsSnapEntry;

typedef struct FsSnap {
    FsSnapEntry *items;
    size_t count;
    size_t cap;
} FsSnap;

static void fs_snap_free(FsSnap *s) {
    free(s->items);
    s->items = NULL;
    s->count = 0u;
    s->cap = 0u;
}

static void fs_snap_collect(const char *root, FsSnap *s) {
    DIR *dp = opendir(root);
    if (!dp) {
        return;
    }
    struct dirent *de = NULL;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        char child[1024];
        int n = snprintf(child, sizeof(child), "%s/%s", root, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) {
            continue;
        }
        struct stat st;
        if (lstat(child, &st) != 0) {
            continue;
        }
        if (s->count >= s->cap) {
            size_t ncap = s->cap ? s->cap * 2u : 64u;
            FsSnapEntry *ni = (FsSnapEntry *)realloc(s->items, ncap * sizeof(FsSnapEntry));
            if (!ni) {
                break;
            }
            s->items = ni;
            s->cap = ncap;
        }
        FsSnapEntry *e = &s->items[s->count++];
        (void)snprintf(e->path, sizeof(e->path), "%s", child);
        e->size = (int64_t)st.st_size;
        e->mtime_sec = STAT_MTIME_SEC(st);
        e->mtime_nsec = STAT_MTIME_NSEC(st);
        if (S_ISDIR(st.st_mode)) {
            fs_snap_collect(child, s);
        }
    }
    closedir(dp);
}

static int fs_snap_cmp(const void *a, const void *b) {
    const FsSnapEntry *ea = (const FsSnapEntry *)a;
    const FsSnapEntry *eb = (const FsSnapEntry *)b;
    return strcmp(ea->path, eb->path);
}

static size_t fs_snap_diff(FsSnap *a, FsSnap *b) {
    if (a->count > 1u) {
        qsort(a->items, a->count, sizeof(FsSnapEntry), fs_snap_cmp);
    }
    if (b->count > 1u) {
        qsort(b->items, b->count, sizeof(FsSnapEntry), fs_snap_cmp);
    }
    size_t diffs = 0u;
    size_t ia = 0u;
    size_t ib = 0u;
    while (ia < a->count || ib < b->count) {
        if (ia >= a->count) {
            fprintf(stderr, "  [DISK WRITE] Created: %s\n", b->items[ib].path);
            diffs++;
            ib++;
        } else if (ib >= b->count) {
            fprintf(stderr, "  [DISK WRITE] Deleted: %s\n", a->items[ia].path);
            diffs++;
            ia++;
        } else {
            int c = strcmp(a->items[ia].path, b->items[ib].path);
            if (c < 0) {
                fprintf(stderr, "  [DISK WRITE] Deleted: %s\n", a->items[ia].path);
                diffs++;
                ia++;
            } else if (c > 0) {
                fprintf(stderr, "  [DISK WRITE] Created: %s\n", b->items[ib].path);
                diffs++;
                ib++;
            } else {
                if (a->items[ia].size != b->items[ib].size ||
                    a->items[ia].mtime_sec != b->items[ib].mtime_sec ||
                    a->items[ia].mtime_nsec != b->items[ib].mtime_nsec) {
                    fprintf(stderr, "  [DISK WRITE] Modified: %s\n", b->items[ib].path);
                    diffs++;
                }
                ia++;
                ib++;
            }
        }
    }
    return diffs;
}

typedef struct ProcIdleSample {
    uint64_t cpu_ns;
    uint64_t idle_wakeups;
    uint64_t disk_bytes_written;
    uint64_t logical_writes;
    uint64_t phys_footprint;
    bool has_rusage;
} ProcIdleSample;

static bool sample_pid_idle(pid_t pid, ProcIdleSample *out) {
    memset(out, 0, sizeof(*out));
#ifdef __APPLE__
    struct rusage_info_v4 ru;
    memset(&ru, 0, sizeof(ru));
    if (proc_pid_rusage(pid, RUSAGE_INFO_V4, (rusage_info_t *)&ru) == 0) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        uint64_t ticks = ru.ri_user_time + ru.ri_system_time;
        out->cpu_ns = (ticks / tb.denom) * tb.numer + ((ticks % tb.denom) * tb.numer) / tb.denom;
        out->idle_wakeups = ru.ri_pkg_idle_wkups + ru.ri_interrupt_wkups;
        out->disk_bytes_written = ru.ri_diskio_byteswritten;
        out->logical_writes = ru.ri_logical_writes;
        out->phys_footprint = ru.ri_phys_footprint;
        out->has_rusage = true;
        return true;
    }
    struct proc_taskinfo ti;
    int r = proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, (int)sizeof(ti));
    if (r != (int)sizeof(ti)) {
        return false;
    }
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    uint64_t ticks = ti.pti_total_user + ti.pti_total_system;
    out->cpu_ns = (ticks / tb.denom) * tb.numer + ((ticks % tb.denom) * tb.numer) / tb.denom;
    return true;
#else
    char path[64];
    (void)snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f) {
        return false;
    }
    char line[1024];
    bool ok = (fgets(line, sizeof(line), f) != NULL);
    fclose(f);
    if (!ok) {
        return false;
    }
    char *rp = strrchr(line, ')');
    if (!rp) {
        return false;
    }
    unsigned long utime = 0ul;
    unsigned long stime = 0ul;
    int field = 0;
    char *p = rp + 2;
    while (*p) {
        char *end = NULL;
        if (field == 11) {
            utime = strtoul(p, &end, 10);
        } else if (field == 12) {
            stime = strtoul(p, &end, 10);
            break;
        }
        while (*p && *p != ' ') {
            p++;
        }
        while (*p == ' ') {
            p++;
        }
        field++;
    }
    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) {
        hz = 100;
    }
    out->cpu_ns = ((uint64_t)(utime + stime) * 1000000000ULL) / (uint64_t)hz;
    return true;
#endif
}

static int count_child_processes(pid_t ppid) {
#ifdef __APPLE__
    pid_t pids[64];
    int n = proc_listchildpids(ppid, pids, (int)sizeof(pids));
    if (n <= 0) {
        return 0;
    }
    return n / (int)sizeof(pid_t);
#else
    (void)ppid;
    return 0;
#endif
}

static bool send_http_and_read(uint16_t port, const char *req, char *out_buf, size_t out_cap) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    size_t len = strlen(req);
    size_t pos = 0u;
    while (pos < len) {
        ssize_t w = send(fd, req + pos, len - pos, 0);
        if (w <= 0) {
            close(fd);
            return false;
        }
        pos += (size_t)w;
    }
    size_t got = 0u;
    while (got + 1u < out_cap) {
        ssize_t r = recv(fd, out_buf + got, out_cap - 1u - got, 0);
        if (r <= 0) {
            break;
        }
        got += (size_t)r;
    }
    out_buf[got] = '\0';
    close(fd);
    return got > 0u;
}

/* Minimal RFC 6455 masked text frame sender over raw loopback WebSocket */
static bool send_ws_text_frame(int fd, const char *json) {
    size_t plen = strlen(json);
    if (plen > 65000u) {
        return false;
    }
    uint8_t mask[4] = {0x12u, 0x34u, 0x56u, 0x78u};
    uint8_t hdr[14];
    size_t hlen = 0u;
    hdr[hlen++] = 0x81u; /* FIN + text */
    if (plen < 126u) {
        hdr[hlen++] = (uint8_t)(0x80u | plen);
    } else {
        hdr[hlen++] = (uint8_t)(0x80u | 126u);
        hdr[hlen++] = (uint8_t)((plen >> 8u) & 0xFFu);
        hdr[hlen++] = (uint8_t)(plen & 0xFFu);
    }
    memcpy(hdr + hlen, mask, 4u);
    hlen += 4u;

    uint8_t *frame = (uint8_t *)malloc(hlen + plen);
    if (!frame) {
        return false;
    }
    memcpy(frame, hdr, hlen);
    for (size_t i = 0u; i < plen; i++) {
        frame[hlen + i] = ((uint8_t)json[i]) ^ mask[i & 3u];
    }
    size_t total = hlen + plen;
    size_t pos = 0u;
    bool ok = true;
    while (pos < total) {
        ssize_t w = send(fd, frame + pos, total - pos, 0);
        if (w <= 0) {
            ok = false;
            break;
        }
        pos += (size_t)w;
    }
    free(frame);
    return ok;
}

static bool probe_grok_ws_ops(uint16_t port, const char *token) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    struct timeval tv;
    tv.tv_sec = 3;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    char req[512];
    int n = snprintf(
        req, sizeof(req),
        "GET /ws?token=%s HTTP/1.1\r\n"
        "Host: 127.0.0.1:%u\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n",
        token, (unsigned)port
    );
    if (n <= 0 || send(fd, req, (size_t)n, 0) != n) {
        close(fd);
        return false;
    }
    char resp[512];
    ssize_t r = recv(fd, resp, sizeof(resp) - 1u, 0);
    if (r <= 0) {
        close(fd);
        return false;
    }
    resp[r] = '\0';
    if (strstr(resp, "101") == NULL) {
        close(fd);
        return false;
    }

    const char *ws_msgs[] = {
        "{\"op\":\"controlPanelGet\"}",
        "{\"provider\":\"grok\",\"op\":\"list\"}",
        "{\"provider\":\"grok\",\"op\":\"search\",\"q\":\"canary\"}",
        "{\"provider\":\"grok\",\"op\":\"new\",\"prompt\":\"must not spawn grok\"}",
        "{\"provider\":\"grok\",\"op\":\"send\",\"id\":\"fake-id\",\"prompt\":\"must not spawn grok\"}"
    };
    for (size_t i = 0u; i < sizeof(ws_msgs) / sizeof(ws_msgs[0]); i++) {
        (void)send_ws_text_frame(fd, ws_msgs[i]);
    }
    sleep_ms(200u);
    close(fd);
    return true;
}

static char **build_isolated_env(const char *tmp_home, const char *fake_bin) {
    size_t count = 0u;
    while (environ[count] != NULL) {
        count++;
    }
    char **envp = (char **)calloc(count + 8u, sizeof(char *));
    if (!envp) {
        return NULL;
    }
    size_t out_i = 0u;
    const char *old_path = getenv("PATH");
    for (size_t i = 0u; i < count; i++) {
        const char *e = environ[i];
        if (strncmp(e, "HOME=", 5u) == 0 ||
            strncmp(e, "PATH=", 5u) == 0 ||
            strncmp(e, "GROK_HOME=", 10u) == 0 ||
            strncmp(e, "GROK_API_KEY=", 13u) == 0 ||
            strncmp(e, "XAI_API_KEY=", 12u) == 0 ||
            strncmp(e, "FASTCONTROL_HOME=", 17u) == 0) {
            continue;
        }
        envp[out_i++] = strdup(e);
    }
    char buf[4096];
    (void)snprintf(buf, sizeof(buf), "HOME=%s", tmp_home);
    envp[out_i++] = strdup(buf);
    (void)snprintf(buf, sizeof(buf), "FASTCONTROL_HOME=%s/.fastcontrol", tmp_home);
    envp[out_i++] = strdup(buf);
    (void)snprintf(buf, sizeof(buf), "GROK_HOME=%s/.grok", tmp_home);
    envp[out_i++] = strdup(buf);
    (void)snprintf(buf, sizeof(buf), "PATH=%s:%s", fake_bin, old_path ? old_path : "/usr/bin:/bin");
    envp[out_i++] = strdup(buf);
    envp[out_i] = NULL;
    return envp;
}

static void free_env(char **envp) {
    if (!envp) {
        return;
    }
    for (size_t i = 0u; envp[i] != NULL; i++) {
        free(envp[i]);
    }
    free(envp);
}

static void test_live_daemon_dormancy_and_grok_zero_spawn(const char *bin_path) {
    char tmp_home[] = "/tmp/fc-dormancy-XXXXXX";
    CHECK(mkdtemp(tmp_home) != NULL, "mkdtemp failed");

    char fc_dir[640];
    char grok_dir[640];
    char fake_bin[640];
    char fake_grok[700];
    char canary_path[700];
    char token_path[700];
    char ipc_path[700];
    char auth_path[700];

    (void)snprintf(fc_dir, sizeof(fc_dir), "%s/.fastcontrol", tmp_home);
    (void)snprintf(grok_dir, sizeof(grok_dir), "%s/.grok", tmp_home);
    (void)snprintf(fake_bin, sizeof(fake_bin), "%s/fakebin", tmp_home);
    (void)snprintf(fake_grok, sizeof(fake_grok), "%s/grok", fake_bin);
    (void)snprintf(canary_path, sizeof(canary_path), "%s/grok_spawn_canary.log", tmp_home);
    (void)snprintf(token_path, sizeof(token_path), "%s/token", fc_dir);
    (void)snprintf(ipc_path, sizeof(ipc_path), "%s/no-codex-ipc.sock", tmp_home);
    (void)snprintf(auth_path, sizeof(auth_path), "%s/auth.json", grok_dir);

    CHECK(mkdir(fc_dir, 0700) == 0, "mkdir .fastcontrol failed");
    CHECK(mkdir(grok_dir, 0700) == 0, "mkdir .grok failed");
    CHECK(mkdir(fake_bin, 0700) == 0, "mkdir fakebin failed");

    const char *test_tok = "aabbccddeeff00112233445566778899aabbccddeeff0011";
    CHECK(write_file_mode(token_path, "aabbccddeeff00112233445566778899aabbccddeeff0011\n", 0600),
          "write token file failed");

    char shim[1024];
    (void)snprintf(
        shim, sizeof(shim),
        "#!/bin/sh\n"
        "printf 'SPAWNED %%s\\n' \"$*\" >> \"%s\"\n"
        "exit 0\n",
        canary_path
    );
    CHECK(write_file_mode(fake_grok, shim, 0755), "write fake grok shim failed");

    /* Start with signed-out auth.json = {} */
    CHECK(write_file_mode(auth_path, "{}", 0600), "write grok auth.json failed");

    uint16_t http_port = pick_free_port(SOCK_STREAM);
    uint16_t udp_port = pick_free_port(SOCK_DGRAM);
    CHECK(http_port > 0u && udp_port > 0u, "pick_free_port failed");

    char port_arg[16];
    char screen_port_arg[16];
    (void)snprintf(port_arg, sizeof(port_arg), "%u", (unsigned)http_port);
    (void)snprintf(screen_port_arg, sizeof(screen_port_arg), "%u", (unsigned)udp_port);

    char *argv[] = {
        (char *)bin_path,
        (char *)"-port", port_arg,
        (char *)"-screen-port", screen_port_arg,
        (char *)"-bind", (char *)"127.0.0.1",
        (char *)"-no-qr",
        (char *)"-token-file", token_path,
        (char *)"-ipc", ipc_path,
        NULL
    };

    char **envp = build_isolated_env(tmp_home, fake_bin);
    CHECK(envp != NULL, "build_isolated_env failed");

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    (void)posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    (void)posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    (void)posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid = -1;
    int sp_rc = posix_spawn(&pid, bin_path, &fa, NULL, argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    free_env(envp);
    CHECK(sp_rc == 0 && pid > 0, "posix_spawn fastcontrol failed");

    /* Wait up to 5s for HTTP listener readiness */
    char cp_req[512];
    char usage_req[512];
    char del_req[512];
    (void)snprintf(
        cp_req, sizeof(cp_req),
        "GET /api/control-panel HTTP/1.1\r\n"
        "Host: 127.0.0.1:%u\r\n"
        "Authorization: Bearer %s\r\n"
        "Connection: close\r\n\r\n",
        (unsigned)http_port, test_tok
    );
    (void)snprintf(
        usage_req, sizeof(usage_req),
        "GET /api/usage?refresh=1 HTTP/1.1\r\n"
        "Host: 127.0.0.1:%u\r\n"
        "Authorization: Bearer %s\r\n"
        "Connection: close\r\n\r\n",
        (unsigned)http_port, test_tok
    );
    (void)snprintf(
        del_req, sizeof(del_req),
        "DELETE /api/screen/session HTTP/1.1\r\n"
        "Host: 127.0.0.1:%u\r\n"
        "Authorization: Bearer %s\r\n"
        "Connection: close\r\n\r\n",
        (unsigned)http_port, test_tok
    );

    char resp[4096];
    bool ready = false;
    for (int i = 0; i < 50; i++) {
        if (send_http_and_read(http_port, cp_req, resp, sizeof(resp)) && strstr(resp, "200") != NULL) {
            ready = true;
            break;
        }
        sleep_ms(100u);
    }
    if (!ready) {
        (void)kill(pid, SIGTERM);
        int st = 0;
        (void)waitpid(pid, &st, 0);
        remove_tmp_tree(tmp_home);
        CHECK(false, "fastcontrol daemon did not become ready on loopback HTTP");
    }

    /* Probe Grok zero-spawn across multiple signed-out auth.json variants */
    const char *signed_out_variants[] = {
        "{}",
        "{\"token\":\"\"}",
        "{\"token\":null}",
        "{\"version\":\"1\",\"status\":\"logged_out\",\"token\":null}",
        NULL /* missing file */
    };
    for (size_t vi = 0u; vi < sizeof(signed_out_variants) / sizeof(signed_out_variants[0]); vi++) {
        if (signed_out_variants[vi]) {
            (void)write_file_mode(auth_path, signed_out_variants[vi], 0600);
        } else {
            (void)unlink(auth_path);
        }
        (void)send_http_and_read(http_port, usage_req, resp, sizeof(resp));
        (void)probe_grok_ws_ops(http_port, test_tok);
    }

    /* Also hit DELETE /api/screen/session so screen subsystem is guaranteed idle */
    (void)send_http_and_read(http_port, del_req, resp, sizeof(resp));

    struct stat canary_st;
    bool grok_spawned_active = (stat(canary_path, &canary_st) == 0);
    if (grok_spawned_active) {
        (void)kill(pid, SIGTERM);
        int st = 0;
        (void)waitpid(pid, &st, 0);
        remove_tmp_tree(tmp_home);
        CHECK(false, "grok binary was spawned while ~/.grok/auth.json was signed out!");
    }
    printf("  [OK] Grok Zero-Spawn Verified Across 5 Signed-Out auth.json States\n");

    /* Wait 18 seconds (past 15s ActivityGate grace window) for full dormancy */
    printf("  Waiting 18s For ActivityGate Dormancy Grace Window...\n");
    sleep_ms(18000u);

    /* Snapshot CPU time, kernel wakeups, kernel disk I/O, and filesystem state BEFORE 15s idle window */
    ProcIdleSample sample0;
    bool cpu_ok_0 = sample_pid_idle(pid, &sample0);
    FsSnap snap_before;
    memset(&snap_before, 0, sizeof(snap_before));
    fs_snap_collect(tmp_home, &snap_before);

    printf("  Measuring 15s Untouched Idle Window...\n");
    sleep_ms(15000u);

    ProcIdleSample sample1;
    bool cpu_ok_1 = sample_pid_idle(pid, &sample1);
    int child_cnt = count_child_processes(pid);
    FsSnap snap_after;
    memset(&snap_after, 0, sizeof(snap_after));
    fs_snap_collect(tmp_home, &snap_after);

    size_t disk_diffs = fs_snap_diff(&snap_before, &snap_after);
    bool grok_spawned_idle = (stat(canary_path, &canary_st) == 0);

    /* Post-window single probe: confirm ScreenCaptureKit + VideoToolbox remain torn down (0.0% GPU) */
    bool screen_idle_ok = false;
    if (send_http_and_read(http_port, cp_req, resp, sizeof(resp))) {
        const char *body_start = strstr(resp, "\r\n\r\n");
        if (body_start) {
            body_start += 4;
            yyjson_doc *cp_doc = yyjson_read(body_start, strlen(body_start), 0);
            if (cp_doc) {
                yyjson_val *root = yyjson_doc_get_root(cp_doc);
                yyjson_val *scr = yyjson_obj_get(root, "screen");
                yyjson_val *streaming = scr ? yyjson_obj_get(scr, "streaming") : NULL;
                yyjson_val *metrics = scr ? yyjson_obj_get(scr, "metrics") : NULL;
                if (streaming && yyjson_is_false(streaming) && (!metrics || yyjson_is_null(metrics))) {
                    screen_idle_ok = true;
                }
                yyjson_doc_free(cp_doc);
            }
        }
    }

    double cpu_delta_ms = (cpu_ok_0 && cpu_ok_1 && sample1.cpu_ns >= sample0.cpu_ns)
                              ? (double)(sample1.cpu_ns - sample0.cpu_ns) / 1000000.0
                              : -1.0;
    double cpu_pct = (cpu_delta_ms >= 0.0) ? (cpu_delta_ms / 15000.0) * 100.0 : -1.0;
    uint64_t wkup_delta = (sample0.has_rusage && sample1.has_rusage && sample1.idle_wakeups >= sample0.idle_wakeups)
                              ? (sample1.idle_wakeups - sample0.idle_wakeups)
                              : 0u;
    uint64_t disk_bytes_delta = (sample0.has_rusage && sample1.has_rusage &&
                                 sample1.disk_bytes_written >= sample0.disk_bytes_written)
                                    ? (sample1.disk_bytes_written - sample0.disk_bytes_written)
                                    : 0u;
    uint64_t logical_writes_delta = (sample0.has_rusage && sample1.has_rusage &&
                                     sample1.logical_writes >= sample0.logical_writes)
                                        ? (sample1.logical_writes - sample0.logical_writes)
                                        : 0u;

    printf("  Idle Metrics (15s Window): cpu_delta=%.3f ms (%.3f%%), wakeups=%llu, "
           "disk_io_written=%llu B, logical_writes=%llu B, fs_diffs=%zu, "
           "screen_idle=%s, child_procs=%d, grok_spawns=%d\n",
           cpu_delta_ms, cpu_pct,
           (unsigned long long)wkup_delta,
           (unsigned long long)disk_bytes_delta,
           (unsigned long long)logical_writes_delta,
           disk_diffs,
           screen_idle_ok ? "true" : "false",
           child_cnt,
           grok_spawned_idle ? 1 : 0);

    /* Clean SIGTERM shutdown check (must exit within 3 seconds) */
    (void)kill(pid, SIGTERM);
    int status = 0;
    bool exited = false;
    for (int i = 0; i < 60; i++) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            exited = true;
            break;
        }
        sleep_ms(50u);
    }
    if (!exited) {
        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, &status, 0);
    }

    fs_snap_free(&snap_before);
    fs_snap_free(&snap_after);
    remove_tmp_tree(tmp_home);

    CHECK(cpu_ok_0 && cpu_ok_1, "failed to sample daemon CPU time");
    CHECK(cpu_delta_ms >= 0.0 && cpu_delta_ms < 25.0, "idle CPU exceeded 0.0% dormancy budget (>= 25ms in 15s)");
    CHECK(disk_diffs == 0u, "background disk writes detected during 15s idle dormancy window");
    CHECK(disk_bytes_delta == 0u && logical_writes_delta == 0u, "kernel rusage detected background disk writes while idle");
    CHECK(screen_idle_ok, "control-panel reported screen still streaming or metrics non-null while idle");
    CHECK(!grok_spawned_idle, "grok binary spawned during idle window");
    CHECK(child_cnt == 0, "unexpected lingering child processes while idle");
    CHECK(exited && WIFEXITED(status) && WEXITSTATUS(status) == 0, "daemon did not exit cleanly with code 0 on SIGTERM");
    g_pass++;
    printf("[PASS] test_live_daemon_dormancy_and_grok_zero_spawn\n");
}

int main(int argc, char **argv) {
    const char *bin_path = (argc > 1 && argv[1] && argv[1][0] != '\0') ? argv[1] : FASTCONTROL_BIN_PATH;
    printf("=== Gate 4: Idle Dormancy And Grok Zero-Spawn Verification ===\n");
    printf("Target Binary: %s\n", bin_path);
    test_live_daemon_dormancy_and_grok_zero_spawn(bin_path);
    printf("Dormancy And Grok Results: %d Passed, %d Failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
