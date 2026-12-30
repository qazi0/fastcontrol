/*
 * fastcontrol: CLI Entrypoint, Token Persistence, and Daemon Lifecycle
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#include "types.h"
#include "screen/fc_gui.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/rand.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifndef _WIN32
#include <arpa/inet.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <netinet/in.h>
#include <poll.h>
#include <pwd.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

#ifndef O_BINARY
#define O_BINARY 0
#endif

static volatile sig_atomic_t g_stop_requested = 0;
static int g_sig_pipe[2] = {-1, -1};

static void handle_signal(int sig) {
    (void)sig;
    g_stop_requested = 1;
    if (g_sig_pipe[1] >= 0) {
        uint8_t b = 1u;
        ssize_t ignored = write(g_sig_pipe[1], &b, 1u);
        (void)ignored;
    }
}

#ifdef _WIN32
static BOOL WINAPI win32_ctrl_handler(DWORD ctrl_type) {
    switch (ctrl_type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            handle_signal(SIGINT);
            return TRUE;
        default:
            return FALSE;
    }
}
#endif

static void detect_home_dir(char *out, size_t cap) {
#ifdef _WIN32
    const char *env_home = getenv("USERPROFILE");
    if (!env_home || env_home[0] == '\0') {
        env_home = getenv("HOME");
    }
    if (env_home && env_home[0] != '\0') {
        (void)snprintf(out, cap, "%s", env_home);
        return;
    }
    const char *hd = getenv("HOMEDRIVE");
    const char *hp = getenv("HOMEPATH");
    if (hd && hd[0] != '\0' && hp && hp[0] != '\0') {
        (void)snprintf(out, cap, "%s%s", hd, hp);
        return;
    }
    const char *tmp = getenv("TEMP");
    (void)snprintf(out, cap, "%s", (tmp && tmp[0] != '\0') ? tmp : ".");
#else
    const char *env_home = getenv("HOME");
    if (env_home && env_home[0] != '\0') {
        (void)snprintf(out, cap, "%s", env_home);
        return;
    }
    struct passwd *pw = getpwuid(getuid());
    if (pw && pw->pw_dir && pw->pw_dir[0] != '\0') {
        (void)snprintf(out, cap, "%s", pw->pw_dir);
        return;
    }
    (void)snprintf(out, cap, "/tmp");
#endif
}

static void trim_str_inplace(char *s) {
    if (!s) {
        return;
    }
    char *start = s;
    while (*start != '\0' && isspace((unsigned char)*start)) {
        start++;
    }
    size_t len = strlen(start);
    while (len > 0u && isspace((unsigned char)start[len - 1u])) {
        len--;
    }
    if (start != s) {
        memmove(s, start, len);
    }
    s[len] = '\0';
}

static void detect_host_name(char *out, size_t cap) {
    out[0] = '\0';
#ifdef __APPLE__
    int pipefd[2];
    if (pipe(pipefd) == 0) {
        (void)fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);

        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attr;
        if (posix_spawn_file_actions_init(&actions) == 0) {
            (void)posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
            (void)posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
            (void)posix_spawn_file_actions_addclose(&actions, pipefd[0]);
            (void)posix_spawn_file_actions_addclose(&actions, pipefd[1]);

            if (posix_spawnattr_init(&attr) == 0) {
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
                (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
#endif
                char *argv[] = {
                    (char *)"scutil",
                    (char *)"--get",
                    (char *)"ComputerName",
                    NULL
                };
                pid_t pid = 0;
                if (posix_spawn(&pid, "/usr/sbin/scutil", &actions, &attr, argv, environ) == 0) {
                    close(pipefd[1]);
                    pipefd[1] = -1;
                    size_t total = 0u;
                    while (total + 1u < cap) {
                        ssize_t r = read(pipefd[0], out + total, cap - 1u - total);
                        if (r < 0) {
                            if (errno == EINTR) {
                                continue;
                            }
                            break;
                        }
                        if (r == 0) {
                            break;
                        }
                        total += (size_t)r;
                    }
                    out[total] = '\0';
                    int status = 0;
                    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
                    }
                    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                        out[0] = '\0';
                    }
                }
                posix_spawnattr_destroy(&attr);
            }
            posix_spawn_file_actions_destroy(&actions);
        }
        close(pipefd[0]);
        if (pipefd[1] >= 0) {
            close(pipefd[1]);
        }
        trim_str_inplace(out);
        if (out[0] != '\0') {
            return;
        }
    }
#elif defined(_WIN32)
    DWORD comp_len = (DWORD)(cap > 1u ? cap - 1u : 0u);
    if (comp_len > 0u && GetComputerNameExA(ComputerNameDnsHostname, out, &comp_len)) {
        out[comp_len] = '\0';
        trim_str_inplace(out);
        if (out[0] != '\0') {
            return;
        }
    }
    const char *cname = getenv("COMPUTERNAME");
    if (cname && cname[0] != '\0') {
        (void)snprintf(out, cap, "%s", cname);
        trim_str_inplace(out);
        if (out[0] != '\0') {
            return;
        }
    }
#endif
    if (gethostname(out, cap) == 0) {
        out[cap - 1u] = '\0';
        size_t len = strlen(out);
        if (len > 6u && strcmp(out + len - 6u, ".local") == 0) {
            out[len - 6u] = '\0';
        }
    }
    if (out[0] == '\0') {
        (void)snprintf(out, cap, "localhost");
    }
}

static bool load_or_create_token(const char *path, char *out_tok, size_t out_cap) {
    if (!path || !out_tok || out_cap < 49u) {
        return false;
    }

    int fd = open(path, O_RDONLY | O_CLOEXEC | O_BINARY);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
            fprintf(stderr, "fastcontrol: token file %s is not a regular file; refusing to overwrite\n", path);
            close(fd);
            return false;
        }
        if ((uint64_t)st.st_size > 4096u) {
            fprintf(stderr, "fastcontrol: token file %s exceeds 4096 bytes; refusing to overwrite\n", path);
            close(fd);
            return false;
        }
        char buf[4097];
        size_t total = 0u;
        for (;;) {
            ssize_t r = read(fd, buf + total, sizeof(buf) - 1u - total);
            if (r < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fprintf(stderr, "fastcontrol: error reading token file %s (%s); refusing to overwrite\n",
                        path, strerror(errno));
                close(fd);
                return false;
            }
            if (r == 0) {
                break;
            }
            total += (size_t)r;
            if (total >= sizeof(buf) - 1u) {
                uint8_t extra = 0u;
                ssize_t more = read(fd, &extra, 1u);
                if (more > 0) {
                    fprintf(stderr, "fastcontrol: token file %s exceeds 4096 bytes; refusing to overwrite\n", path);
                    close(fd);
                    return false;
                }
                break;
            }
        }
        close(fd);
        buf[total] = '\0';
        trim_str_inplace(buf);
        size_t tlen = strlen(buf);
        if (tlen >= out_cap) {
            fprintf(stderr, "fastcontrol: token in %s is %zu bytes (max %zu); refusing to overwrite\n",
                    path, tlen, out_cap - 1u);
            return false;
        }
        if (tlen >= 32u) {
            memcpy(out_tok, buf, tlen + 1u);
            return true;
        }
        /* File exists but is empty or too short (< 32 chars): generate a fresh token */
    } else if (errno != ENOENT) {
        fprintf(stderr, "fastcontrol: cannot open token file %s (%s); refusing to overwrite\n",
                path, strerror(errno));
        return false;
    }

    unsigned char rnd[24];
    if (RAND_bytes(rnd, (int)sizeof(rnd)) != 1) {
#ifdef __APPLE__
        arc4random_buf(rnd, sizeof(rnd));
#else
        return false;
#endif
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0u; i < sizeof(rnd); i++) {
        out_tok[i * 2u] = hex[(rnd[i] >> 4) & 0x0fu];
        out_tok[i * 2u + 1u] = hex[rnd[i] & 0x0fu];
    }
    out_tok[48] = '\0';

    char file_buf[64];
    int n = snprintf(file_buf, sizeof(file_buf), "%s\n", out_tok);
    if (n < 0 || (size_t)n >= sizeof(file_buf)) {
        return false;
    }
    return write_file_atomic(path, file_buf, (size_t)n, 0600u);
}

static bool is_loopback_ip(const char *ip) {
    if (!ip || ip[0] == '\0') {
        return false;
    }
    if (strcmp(ip, "localhost") == 0 || strcmp(ip, "::1") == 0) {
        return true;
    }
    struct in_addr v4;
    if (inet_pton(AF_INET, ip, &v4) == 1) {
        uint32_t host_ip = ntohl(v4.s_addr);
        return (host_ip & 0xff000000u) == 0x7f000000u;
    }
    return false;
}

static void print_usage(const char *prog) {
    printf(
        "Usage: %s [options]\n"
        "  -port <int>        Port to listen on (default %d)\n"
        "  -screen-port <int> UDP port for screen streaming (default %d)\n"
        "  -no-screen         Disable native screen streaming host\n"
        "  -app               Open the native desktop app window\n"
        "  -menubar           Run with macOS menu bar status popover\n"
        "  -bind <spec>       Comma-separated IPs or 'auto' (default auto)\n"
        "  -token-file <path> Pairing token file (default ~/.fastcontrol/token)\n"
        "  -ipc <path>        Desktop app IPC socket (default ~/.codex/ipc/ipc.sock)\n"
        "  -tls               Encrypt non-loopback network connections\n"
        "  -no-qr             Do not print the pairing QR code\n"
        "  -pair              Show the running relay's pairing QR and exit\n"
        "  -speech-status     Print local speech model availability as JSON and exit\n"
        "  -install-speech    Download and prepare the local speech model\n"
        "  -usage-json        Print local usage report as JSON and exit\n"
        "  gui <subcommand>   Native desktop GUI observation and automation CLI\n"
        "  mcp [--target id]  Native MCP stdio JSON-RPC 2.0 server\n",
        prog ? prog : "fastcontrol",
        DEFAULT_PORT,
        DEFAULT_SCREEN_PORT
    );
}

static bool parse_bool_str(const char *val, bool *out) {
    if (!val) {
        return false;
    }
    if (strcmp(val, "1") == 0 || strcmp(val, "true") == 0 || strcmp(val, "TRUE") == 0 || strcmp(val, "t") == 0) {
        *out = true;
        return true;
    }
    if (strcmp(val, "0") == 0 || strcmp(val, "false") == 0 || strcmp(val, "FALSE") == 0 || strcmp(val, "f") == 0) {
        *out = false;
        return true;
    }
    return false;
}

static bool parse_cli(int argc, char **argv, RelayConfig *cfg, bool *show_help) {
    *show_help = false;
    memset(cfg, 0, sizeof(*cfg));
    cfg->port = DEFAULT_PORT;
    cfg->screen_port = DEFAULT_SCREEN_PORT;
    (void)snprintf(cfg->bind_spec, sizeof(cfg->bind_spec), "auto");
    detect_home_dir(cfg->home_dir, sizeof(cfg->home_dir));
    detect_host_name(cfg->host_name, sizeof(cfg->host_name));
    (void)snprintf(cfg->token_file, sizeof(cfg->token_file), "%s/.fastcontrol/token", cfg->home_dir);
#ifdef _WIN32
    (void)snprintf(cfg->ipc_path, sizeof(cfg->ipc_path), "\\\\.\\pipe\\codex-ipc");
#else
    (void)snprintf(cfg->ipc_path, sizeof(cfg->ipc_path), "%s/.codex/ipc/ipc.sock", cfg->home_dir);
#endif

    bool has_explicit_flag = false;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
#ifdef __APPLE__
        if (strncmp(arg, "-psn_", 5u) == 0) {
            continue;
        }
#endif
        has_explicit_flag = true;
#ifdef _WIN32
        if (strncmp(arg, "fastcontrol://", 14u) == 0) {
            (void)snprintf(cfg->launch_url, sizeof(cfg->launch_url), "%s", arg);
            cfg->mode_app = true;
            continue;
        }
#endif
        if (arg[0] != '-') {
            fprintf(stderr, "Unexpected argument: %s\n", arg);
            return false;
        }
        const char *name = arg + 1;
        if (name[0] == '-') {
            name++;
        }
        const char *eq = strchr(name, '=');
        char key[64];
        const char *val = NULL;
        if (eq) {
            size_t klen = (size_t)(eq - name);
            if (klen >= sizeof(key)) {
                fprintf(stderr, "Unknown flag: %s\n", arg);
                return false;
            }
            memcpy(key, name, klen);
            key[klen] = '\0';
            val = eq + 1;
        } else {
            (void)snprintf(key, sizeof(key), "%s", name);
        }

        if (strcmp(key, "h") == 0 || strcmp(key, "help") == 0) {
            *show_help = true;
            return true;
        } else if (strcmp(key, "port") == 0) {
            if (!val) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "Missing value for -port\n");
                    return false;
                }
                val = argv[++i];
            }
            char *endp = NULL;
            long p = strtol(val, &endp, 10);
            if (!endp || *endp != '\0' || p <= 0 || p > 65535) {
                fprintf(stderr, "Invalid port: %s\n", val);
                return false;
            }
            cfg->port = (int)p;
        } else if (strcmp(key, "screen-port") == 0) {
            if (!val) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "Missing value for -screen-port\n");
                    return false;
                }
                val = argv[++i];
            }
            char *endp = NULL;
            long p = strtol(val, &endp, 10);
            if (!endp || *endp != '\0' || p < 0 || p > 65535) {
                fprintf(stderr, "Invalid screen port: %s\n", val);
                return false;
            }
            cfg->screen_port = (uint16_t)p;
        } else if (strcmp(key, "no-screen") == 0) {
            if (val) {
                if (!parse_bool_str(val, &cfg->no_screen)) {
                    fprintf(stderr, "Invalid boolean for -no-screen: %s\n", val);
                    return false;
                }
            } else {
                cfg->no_screen = true;
            }
        } else if (strcmp(key, "app") == 0) {
            if (val) {
                if (!parse_bool_str(val, &cfg->mode_app)) {
                    fprintf(stderr, "Invalid boolean for -app: %s\n", val);
                    return false;
                }
            } else {
                cfg->mode_app = true;
            }
        } else if (strcmp(key, "menubar") == 0) {
            if (val) {
                if (!parse_bool_str(val, &cfg->mode_menubar)) {
                    fprintf(stderr, "Invalid boolean for -menubar: %s\n", val);
                    return false;
                }
            } else {
                cfg->mode_menubar = true;
            }
        } else if (strcmp(key, "bind") == 0) {
            if (!val) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "Missing value for -bind\n");
                    return false;
                }
                val = argv[++i];
            }
            (void)snprintf(cfg->bind_spec, sizeof(cfg->bind_spec), "%s", val);
        } else if (strcmp(key, "token-file") == 0) {
            if (!val) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "Missing value for -token-file\n");
                    return false;
                }
                val = argv[++i];
            }
            (void)snprintf(cfg->token_file, sizeof(cfg->token_file), "%s", val);
        } else if (strcmp(key, "ipc") == 0) {
            if (!val) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "Missing value for -ipc\n");
                    return false;
                }
                val = argv[++i];
            }
            (void)snprintf(cfg->ipc_path, sizeof(cfg->ipc_path), "%s", val);
        } else if (strcmp(key, "asar") == 0) {
            if (!val) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "Missing value for -asar\n");
                    return false;
                }
                (void)argv[++i];
            }
        } else if (strcmp(key, "tls") == 0) {
            if (val) {
                if (!parse_bool_str(val, &cfg->use_tls)) {
                    fprintf(stderr, "Invalid boolean for -tls: %s\n", val);
                    return false;
                }
            } else {
                cfg->use_tls = true;
            }
        } else if (strcmp(key, "no-qr") == 0) {
            if (val) {
                if (!parse_bool_str(val, &cfg->no_qr)) {
                    fprintf(stderr, "Invalid boolean for -no-qr: %s\n", val);
                    return false;
                }
            } else {
                cfg->no_qr = true;
            }
        } else if (strcmp(key, "pair") == 0) {
            if (val) {
                if (!parse_bool_str(val, &cfg->mode_pair)) {
                    fprintf(stderr, "Invalid boolean for -pair: %s\n", val);
                    return false;
                }
            } else {
                cfg->mode_pair = true;
            }
        } else if (strcmp(key, "speech-status") == 0) {
            if (val) {
                if (!parse_bool_str(val, &cfg->mode_speech_status)) {
                    fprintf(stderr, "Invalid boolean for -speech-status: %s\n", val);
                    return false;
                }
            } else {
                cfg->mode_speech_status = true;
            }
        } else if (strcmp(key, "install-speech") == 0) {
            if (val) {
                if (!parse_bool_str(val, &cfg->mode_install_speech)) {
                    fprintf(stderr, "Invalid boolean for -install-speech: %s\n", val);
                    return false;
                }
            } else {
                cfg->mode_install_speech = true;
            }
        } else if (strcmp(key, "usage-json") == 0) {
            if (val) {
                if (!parse_bool_str(val, &cfg->mode_usage_json)) {
                    fprintf(stderr, "Invalid boolean for -usage-json: %s\n", val);
                    return false;
                }
            } else {
                cfg->mode_usage_json = true;
            }
        } else {
            fprintf(stderr, "Unknown flag: %s\n", arg);
            return false;
        }
    }
#ifdef __APPLE__
    if (!has_explicit_flag) {
        char exe_path[PATH_MAX];
        uint32_t exe_sz = (uint32_t)sizeof(exe_path);
        if (_NSGetExecutablePath(exe_path, &exe_sz) == 0 &&
            strstr(exe_path, ".app/Contents/MacOS/") != NULL) {
            cfg->mode_app = true;
        }
    }
#else
    (void)has_explicit_flag;
#endif
    return true;
}

#if defined(__APPLE__) || defined(_WIN32)
static bool is_local_port_listening(int port) {
    if (port <= 0 || port > 65535) {
        return false;
    }
#ifdef _WIN32
    SOCKET fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == INVALID_SOCKET) {
        return false;
    }
    u_long nb = 1u;
    (void)ioctlsocket(fd, FIONBIO, &nb);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    bool listening = false;
    int rc = connect(fd, (struct sockaddr *)&addr, (int)sizeof(addr));
    if (rc == 0) {
        listening = true;
    } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
        fd_set wfds;
        fd_set efds;
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(fd, &wfds);
        FD_SET(fd, &efds);
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 150000;
        if (select(0, NULL, &wfds, &efds, &tv) > 0 && FD_ISSET(fd, &wfds)) {
            int so_err = 0;
            int slen = (int)sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&so_err, &slen) == 0 && so_err == 0) {
                listening = true;
            }
        }
    }
    closesocket(fd);
    return listening;
#else
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    bool listening = false;
    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc == 0) {
        listening = true;
    } else if (errno == EINPROGRESS) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        if (poll(&pfd, 1, 150) > 0 && (pfd.revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                listening = true;
            }
        }
    }
    close(fd);
    return listening;
#endif
}
#endif

static size_t split_bind_spec(const char *spec, char out_ips[][64], size_t max_ips, char *preferred, size_t pref_cap) {
    size_t count = 0u;
    preferred[0] = '\0';
    const char *p = spec;
    while (*p != '\0' && count < max_ips) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        char item[64];
        size_t copy_n = len < sizeof(item) - 1u ? len : sizeof(item) - 1u;
        memcpy(item, p, copy_n);
        item[copy_n] = '\0';
        trim_str_inplace(item);
        if (item[0] != '\0') {
            (void)snprintf(out_ips[count], 64u, "%s", item);
            (void)snprintf(preferred, pref_cap, "%s", item);
            count++;
        }
        if (!comma) {
            break;
        }
        p = comma + 1;
    }
    if (preferred[0] == '\0') {
        (void)snprintf(preferred, pref_cap, "127.0.0.1");
    }
    return count;
}

int main(int argc, char **argv) {
#ifdef _WIN32
    {
        HANDLE self_proc = GetCurrentProcess();
        (void)SetPriorityClass(self_proc, PROCESS_MODE_BACKGROUND_END);
        DWORD cur_prio = GetPriorityClass(self_proc);
        if (cur_prio == BELOW_NORMAL_PRIORITY_CLASS || cur_prio == IDLE_PRIORITY_CLASS) {
            (void)SetPriorityClass(self_proc, NORMAL_PRIORITY_CLASS);
        }
    }
    (void)SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    fc_win32_net_init();
#endif
#ifdef SIGPIPE
    (void)signal(SIGPIPE, SIG_IGN);
#endif
    if (argc >= 2 && argv[1] != NULL) {
        if (strcmp(argv[1], "gui") == 0) {
            return fc_gui_cli_main(argc - 1, argv + 1);
        }
        if (strcmp(argv[1], "mcp") == 0) {
            return fc_mcp_main(argc - 1, argv + 1);
        }
    }
    RelayConfig cfg;
    bool show_help = false;
    if (!parse_cli(argc, argv, &cfg, &show_help)) {
        print_usage(argv[0]);
        return 2;
    }
    if (show_help) {
        print_usage(argv[0]);
        return 0;
    }

    /* One-shot CLI modes */
    if (cfg.mode_pair) {
        uint8_t *raw = NULL;
        size_t raw_len = 0u;
        if (!read_file_bounded(cfg.token_file, 4096u, &raw, &raw_len)) {
            fprintf(stderr, "Install and start fastcontrol before pairing\n");
            return 1;
        }
        char tok[256];
        size_t cn = raw_len < sizeof(tok) - 1u ? raw_len : sizeof(tok) - 1u;
        memcpy(tok, raw, cn);
        tok[cn] = '\0';
        free(raw);
        trim_str_inplace(tok);
        RelayStatus st = pairing_cli_fetch_and_print(cfg.port, tok);
        return st == STATUS_OK ? 0 : 1;
    }

    if (cfg.mode_install_speech) {
        SpeechManager *sp = speech_create(cfg.home_dir);
        if (!sp) {
            fprintf(stderr, "Could not initialize speech manager\n");
            return 1;
        }
        char err_buf[256];
        err_buf[0] = '\0';
        RelayStatus st = speech_install_sync(sp, err_buf, sizeof(err_buf));
        speech_destroy(sp);
        if (st != STATUS_OK) {
            fprintf(stderr, "%s\n", err_buf[0] ? err_buf : "Speech installation failed");
            return 1;
        }
        printf("Local Speech Transcription Is Ready\n");
        return 0;
    }

    if (cfg.mode_speech_status) {
        SpeechManager *sp = speech_create(cfg.home_dir);
        if (!sp) {
            fprintf(stderr, "Could not initialize speech manager\n");
            return 1;
        }
        size_t len = 0u;
        char *json = speech_status_json(sp, &len);
        speech_destroy(sp);
        if (!json) {
            fprintf(stderr, "Could not read speech status\n");
            return 1;
        }
        size_t nw = fwrite(json, 1u, len, stdout);
        (void)nw;
        (void)fputc('\n', stdout);
        free(json);
        return 0;
    }

    if (cfg.mode_usage_json) {
        UsageManager *um = usage_create(cfg.home_dir, cfg.host_name);
        if (!um) {
            fprintf(stderr, "Could not initialize usage manager\n");
            return 1;
        }
        size_t len = 0u;
        char *json = usage_collect_json(um, true, &len);
        usage_destroy(um);
        if (!json) {
            fprintf(stderr, "Could not collect usage report\n");
            return 1;
        }
        size_t nw = fwrite(json, 1u, len, stdout);
        (void)nw;
        (void)fputc('\n', stdout);
        free(json);
        return 0;
    }

#if defined(__APPLE__) || defined(_WIN32)
    /* If launched as desktop GUI while the local FastControl daemon is already running,
     * attach purely as a desktop client without touching the running daemon or ports. */
    if (cfg.mode_app && is_local_port_listening(cfg.port)) {
        return host_run_desktop_app(NULL, NULL, &cfg);
    }
#endif

    /* Server mode */
#ifdef _WIN32
    if (fc_wakeup_pipe(g_sig_pipe) == 0) {
        (void)fcntl(g_sig_pipe[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(g_sig_pipe[1], F_SETFD, FD_CLOEXEC);
        int fl0 = fcntl(g_sig_pipe[0], F_GETFL, 0);
        int fl1 = fcntl(g_sig_pipe[1], F_GETFL, 0);
        if (fl0 >= 0) (void)fcntl(g_sig_pipe[0], F_SETFL, fl0 | O_NONBLOCK);
        if (fl1 >= 0) (void)fcntl(g_sig_pipe[1], F_SETFL, fl1 | O_NONBLOCK);
    }
    (void)SetConsoleCtrlHandler(win32_ctrl_handler, TRUE);
    (void)signal(SIGINT, handle_signal);
    (void)signal(SIGTERM, handle_signal);
#else
    if (pipe(g_sig_pipe) == 0) {
        (void)fcntl(g_sig_pipe[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(g_sig_pipe[1], F_SETFD, FD_CLOEXEC);
        int fl0 = fcntl(g_sig_pipe[0], F_GETFL, 0);
        int fl1 = fcntl(g_sig_pipe[1], F_GETFL, 0);
        if (fl0 >= 0) (void)fcntl(g_sig_pipe[0], F_SETFL, fl0 | O_NONBLOCK);
        if (fl1 >= 0) (void)fcntl(g_sig_pipe[1], F_SETFL, fl1 | O_NONBLOCK);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);
#endif

    if (!load_or_create_token(cfg.token_file, cfg.token, sizeof(cfg.token))) {
        fprintf(stderr, "fastcontrol: failed to load or write token file %s\n", cfg.token_file);
        return 1;
    }

    char bind_ips[32][64];
    char preferred_ip[64];
    size_t bind_count = 0u;
    if (strcmp(cfg.bind_spec, "auto") == 0) {
        bind_count = net_discover_addrs(bind_ips, 32u, preferred_ip, sizeof(preferred_ip));
        if (bind_count == 0u) {
            (void)snprintf(bind_ips[0], sizeof(bind_ips[0]), "127.0.0.1");
            (void)snprintf(preferred_ip, sizeof(preferred_ip), "127.0.0.1");
            bind_count = 1u;
        }
    } else {
        bind_count = split_bind_spec(cfg.bind_spec, bind_ips, 32u, preferred_ip, sizeof(preferred_ip));
        if (bind_count == 0u) {
            fprintf(stderr, "fastcontrol: no valid bind addresses in %s\n", cfg.bind_spec);
            return 1;
        }
    }

    const char *bind_ptrs[32];
    for (size_t i = 0u; i < bind_count; i++) {
        bind_ptrs[i] = bind_ips[i];
    }

    char local_host[256] = "";
    bool has_local_host = net_local_hostname(local_host, sizeof(local_host));
    char ts_host[256] = "";
    bool has_ts_host = net_tailscale_hostname(ts_host, sizeof(ts_host));

    TlsContext *tls_ctx = NULL;
    char pin_hex[65];
    pin_hex[0] = '\0';
    if (cfg.use_tls) {
        const char *san_ptrs[40];
        size_t san_count = 0u;
        for (size_t i = 0u; i < bind_count && san_count < 32u; i++) {
            san_ptrs[san_count++] = bind_ips[i];
        }
        if (has_local_host) {
            san_ptrs[san_count++] = local_host;
        }
        if (has_ts_host) {
            san_ptrs[san_count++] = ts_host;
        }
        san_ptrs[san_count++] = "localhost";
        san_ptrs[san_count++] = "127.0.0.1";
        san_ptrs[san_count++] = "::1";

        char tls_dir[PATH_MAX];
        (void)snprintf(tls_dir, sizeof(tls_dir), "%s/.fastcontrol/tls", cfg.home_dir);
        RelayStatus tst = tls_create(tls_dir, san_ptrs, san_count, &tls_ctx, pin_hex);
        if (tst != STATUS_OK) {
            fprintf(stderr, "fastcontrol: failed to initialize TLS identity (%d)\n", (int)tst);
            return 1;
        }
    }

    Hub *hub = hub_create(&cfg);
    if (!hub) {
        fprintf(stderr, "fastcontrol: failed to create hub\n");
        if (tls_ctx) {
            tls_destroy(tls_ctx);
        }
        return 1;
    }

    /* Seed non-loopback addresses (plus .local and .ts.net hostnames) and TLS pin on Hub before server starts */
    char init_urls[32][256];
    const char *init_url_ptrs[32];
    size_t init_url_count = 0u;
    const char *ext_scheme = cfg.use_tls ? "https" : "http";
    for (size_t i = 0u; i < bind_count && init_url_count < 32u; i++) {
        if (!is_loopback_ip(bind_ips[i])) {
            if (strchr(bind_ips[i], ':') != NULL) {
                (void)snprintf(init_urls[init_url_count], sizeof(init_urls[0]), "%s://[%s]:%d",
                               ext_scheme, bind_ips[i], cfg.port);
            } else {
                (void)snprintf(init_urls[init_url_count], sizeof(init_urls[0]), "%s://%s:%d",
                               ext_scheme, bind_ips[i], cfg.port);
            }
            init_url_count++;
        }
    }
    if (init_url_count > 0u) {
        if (has_local_host && init_url_count < 32u) {
            (void)snprintf(init_urls[init_url_count], sizeof(init_urls[0]), "%s://%s:%d",
                           ext_scheme, local_host, cfg.port);
            init_url_count++;
        }
        if (has_ts_host && init_url_count < 32u) {
            (void)snprintf(init_urls[init_url_count], sizeof(init_urls[0]), "%s://%s:%d",
                           ext_scheme, ts_host, cfg.port);
            init_url_count++;
        }
    }
    if (init_url_count > 1u) {
        qsort(init_urls, init_url_count, sizeof(init_urls[0]), net_compare_url_priority);
    }
    for (size_t i = 0u; i < init_url_count; i++) {
        init_url_ptrs[i] = init_urls[i];
    }
    hub_set_addresses(hub, init_url_ptrs, init_url_count, pin_hex);

    ScreenHost *screen_host = NULL;
    if (!cfg.no_screen) {
        char fp12[13];
        hub_compute_token_fp12(hub, fp12);
        screen_host = screen_host_create(hub, cfg.screen_port, cfg.home_dir, cfg.host_name, fp12);
        if (screen_host) {
            hub_set_screen_host(hub, screen_host);
        }
#ifdef FC_ENABLE_SCREEN_HOST
        else {
            fprintf(stderr, "fastcontrol: screen host unavailable (failed to initialize screen host for UDP port %u)\n",
                    (unsigned int)cfg.screen_port);
        }
#endif
    }
    control_panel_init(hub);
    if (screen_host && screen_host_start(screen_host) != STATUS_OK) {
        fprintf(stderr, "fastcontrol: screen host unavailable on UDP port %u\n", (unsigned int)cfg.screen_port);
        hub_set_screen_host(hub, NULL);
        screen_host_destroy(screen_host);
        screen_host = NULL;
    }

    hub_start(hub);

    HttpServer *srv = NULL;
    RelayStatus hst = http_server_start(hub, tls_ctx, bind_ptrs, bind_count, cfg.port, &srv);
    if (hst != STATUS_OK) {
        fprintf(stderr, "fastcontrol: failed to start HTTP server on port %d (%d)\n", cfg.port, (int)hst);
        if (screen_host) {
            screen_host_stop(screen_host);
            hub_set_screen_host(hub, NULL);
            screen_host_destroy(screen_host);
        }
        hub_stop(hub);
        hub_destroy(hub);
        if (tls_ctx) {
            tls_destroy(tls_ctx);
        }
        if (g_sig_pipe[0] >= 0) close(g_sig_pipe[0]);
        if (g_sig_pipe[1] >= 0) close(g_sig_pipe[1]);
        return 1;
    }

    /* Format and print pairing links and optional terminal QR */
    const char *pref_scheme = (cfg.use_tls && !is_loopback_ip(preferred_ip)) ? "https" : "http";
    char base_url[256];
    (void)snprintf(base_url, sizeof(base_url), "%s://%s:%d", pref_scheme, preferred_ip, cfg.port);

    char web_url[512];
    if (pin_hex[0] != '\0') {
        (void)snprintf(web_url, sizeof(web_url), "%s/#t=%s&pin=%s", base_url, cfg.token, pin_hex);
    } else {
        (void)snprintf(web_url, sizeof(web_url), "%s/#t=%s", base_url, cfg.token);
    }

    char bound_urls[32][256];
    const char *bound_ptrs[32];
    char cur_pin[65];
    size_t bound_count = hub_get_addresses(hub, bound_urls, 32u, cur_pin, sizeof(cur_pin));
    for (size_t i = 0u; i < bound_count; i++) {
        bound_ptrs[i] = bound_urls[i];
    }

    char app_url[2048];
    app_url[0] = '\0';
    if (bound_count == 0u ||
        pairing_build_link(cfg.host_name, bound_ptrs, bound_count, cfg.token, cur_pin, app_url, sizeof(app_url)) != STATUS_OK) {
        char enc_base[512];
        char enc_host[512];
        if (!url_encode(base_url, enc_base, sizeof(enc_base))) {
            (void)snprintf(enc_base, sizeof(enc_base), "%s", base_url);
        }
        if (!url_encode(cfg.host_name, enc_host, sizeof(enc_host))) {
            (void)snprintf(enc_host, sizeof(enc_host), "%s", cfg.host_name);
        }
        if (pin_hex[0] != '\0') {
            (void)snprintf(app_url, sizeof(app_url),
                           "fastcontrol://pair?url=%s&t=%s&name=%s&pin=%s",
                           enc_base, cfg.token, enc_host, pin_hex);
        } else {
            (void)snprintf(app_url, sizeof(app_url),
                           "fastcontrol://pair?url=%s&t=%s&name=%s",
                           enc_base, cfg.token, enc_host);
        }
    }

    printf("\nOpen on your phone:\n  %s\n\nPair the Android app:\n  %s\n\n", web_url, app_url);
    if (!cfg.no_qr) {
        qr_print_terminal(cfg.use_tls ? app_url : web_url);
    }
    (void)fflush(stdout);

    if (cfg.mode_app) {
        (void)host_run_desktop_app(hub, screen_host, &cfg);
    } else if (cfg.mode_menubar) {
        (void)host_run_menubar_app(hub, screen_host);
    } else if (!g_stop_requested && host_run_daemon_loop(g_sig_pipe[0], &cfg) < 0) {
        while (!g_stop_requested) {
            if (g_sig_pipe[0] >= 0) {
                struct pollfd pfd;
                pfd.fd = g_sig_pipe[0];
                pfd.events = POLLIN;
                pfd.revents = 0;
                int pr = poll(&pfd, 1, -1);
                if (pr > 0 && (pfd.revents & POLLIN) != 0) {
                    uint8_t drain[16];
                    ssize_t r = read(g_sig_pipe[0], drain, sizeof(drain));
                    (void)r;
                }
            } else {
#ifdef _WIN32
                Sleep(100);
#else
                pause();
#endif
            }
        }
    }

    hub_begin_shutdown(hub);
    http_server_stop(srv);
    http_server_destroy(srv);
    if (screen_host) {
        screen_host_stop(screen_host);
        hub_set_screen_host(hub, NULL);
        screen_host_destroy(screen_host);
    }
    hub_stop(hub);
    hub_destroy(hub);
    if (tls_ctx) {
        tls_destroy(tls_ctx);
    }
    if (g_sig_pipe[0] >= 0) {
        close(g_sig_pipe[0]);
        g_sig_pipe[0] = -1;
    }
    if (g_sig_pipe[1] >= 0) {
        close(g_sig_pipe[1]);
        g_sig_pipe[1] = -1;
    }
    return 0;
}
