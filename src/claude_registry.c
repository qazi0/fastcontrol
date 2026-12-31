#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include "claude_registry.h"
#include "types.h"

#include <ctype.h>
#ifndef _WIN32
#include <dirent.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <sys/sysctl.h>
#elif defined(_WIN32)
#include <windows.h>
#endif

/* --- Helpers --- */

static const char *reg_jstr(yyjson_val *obj, const char *key) {
    if (!obj || !yyjson_is_obj(obj)) return "";
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_str(v)) return "";
    return yyjson_get_str(v);
}

static bool reg_jint64(yyjson_val *obj, const char *key, int64_t *out) {
    if (!obj || !yyjson_is_obj(obj)) return false;
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_num(v)) return false;
    if (yyjson_is_sint(v)) {
        *out = yyjson_get_sint(v);
        return true;
    }
    if (yyjson_is_uint(v)) {
        *out = (int64_t)yyjson_get_uint(v);
        return true;
    }
    *out = (int64_t)yyjson_get_real(v);
    return true;
}

static int64_t reg_days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= (m <= 2u) ? 1 : 0;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m + (m > 2u ? (unsigned)-3 : 9u)) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static int reg_month_index(const char *mon3) {
    static const char *const kMonths[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    for (int i = 0; i < 12; i++) {
        if (strncasecmp(mon3, kMonths[i], 3) == 0) return i + 1;
    }
    return 0;
}

static bool reg_parse_digits(const char *s, size_t n, int *out) {
    int v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return true;
}

bool claude_parse_proc_start(const char *s, int64_t *out_utc_sec, int64_t *out_local_sec) {
    if (out_utc_sec) *out_utc_sec = 0;
    if (out_local_sec) *out_local_sec = 0;
    if (!s || !s[0]) return false;

    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
    if (len == 0) return false;

    /* Case 1: Pure numeric epoch seconds or milliseconds */
    bool all_digits = true;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            all_digits = false;
            break;
        }
    }
    if (all_digits && len <= 19) {
        char buf[24];
        memcpy(buf, s, len);
        buf[len] = '\0';
        int64_t v = strtoll(buf, NULL, 10);
        if (v > 100000000000LL) v /= 1000; /* ms -> s */
        if (out_utc_sec) *out_utc_sec = v;
        if (out_local_sec) *out_local_sec = v;
        return v > 0;
    }

    /* Case 2: RFC3339 e.g. 2026-12-24T18:03:23Z */
    if (len >= 19 && s[4] == '-' && s[7] == '-' && (s[10] == 'T' || s[10] == ' ')) {
        int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
        if (reg_parse_digits(s, 4, &yr) && reg_parse_digits(s + 5, 2, &mo) &&
            reg_parse_digits(s + 8, 2, &dy) && reg_parse_digits(s + 11, 2, &hr) &&
            reg_parse_digits(s + 14, 2, &mn) && reg_parse_digits(s + 17, 2, &sc) &&
            mo >= 1 && mo <= 12 && dy >= 1 && dy <= 31) {
            int64_t days = reg_days_from_civil((int64_t)yr, (unsigned)mo, (unsigned)dy);
            int64_t sec = days * 86400 + (int64_t)hr * 3600 + (int64_t)mn * 60 + (int64_t)sc;
            if (out_utc_sec) *out_utc_sec = sec;
            if (out_local_sec) *out_local_sec = sec;
            return true;
        }
    }

    /* Case 3: ctime / lstart format "Thu Dec 24 18:03:23 2026" */
    char copy[64];
    if (len >= sizeof(copy)) return false;
    memcpy(copy, s, len);
    copy[len] = '\0';

    char wday[16] = {0}, mon[16] = {0};
    int dy = 0, hr = 0, mn = 0, sc = 0, yr = 0;
    if (sscanf(copy, "%15s %15s %d %d:%d:%d %d", wday, mon, &dy, &hr, &mn, &sc, &yr) == 7) {
        int mo = reg_month_index(mon);
        if (mo >= 1 && mo <= 12 && dy >= 1 && dy <= 31 &&
            hr >= 0 && hr <= 23 && mn >= 0 && mn <= 59 && sc >= 0 && sc <= 60 && yr >= 1970) {
            int64_t days = reg_days_from_civil((int64_t)yr, (unsigned)mo, (unsigned)dy);
            int64_t utc_sec = days * 86400 + (int64_t)hr * 3600 + (int64_t)mn * 60 + (int64_t)sc;
            struct tm ltm;
            memset(&ltm, 0, sizeof(ltm));
            ltm.tm_year = yr - 1900;
            ltm.tm_mon = mo - 1;
            ltm.tm_mday = dy;
            ltm.tm_hour = hr;
            ltm.tm_min = mn;
            ltm.tm_sec = sc;
            ltm.tm_isdst = -1;
            time_t loc_sec = mktime(&ltm);
            if (out_utc_sec) *out_utc_sec = utc_sec;
            if (out_local_sec) *out_local_sec = (loc_sec != (time_t)-1) ? (int64_t)loc_sec : utc_sec;
            return true;
        }
    }
    return false;
}

bool claude_pid_info(pid_t pid, int64_t *out_start_sec, char *out_comm, size_t comm_cap) {
    if (out_start_sec) *out_start_sec = 0;
    if (out_comm && comm_cap > 0) out_comm[0] = '\0';
    if (pid <= 1) return false;

#ifdef __APPLE__
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    struct kinfo_proc kp;
    memset(&kp, 0, sizeof(kp));
    size_t klen = sizeof(kp);
    if (sysctl(mib, 4, &kp, &klen, NULL, 0) != 0 || klen == 0) {
        return false;
    }
    if (kp.kp_proc.p_pid != pid) return false;
    if (out_start_sec) *out_start_sec = (int64_t)kp.kp_proc.p_starttime.tv_sec;
    if (out_comm && comm_cap > 0) {
        snprintf(out_comm, comm_cap, "%s", kp.kp_proc.p_comm);
    }
    return true;
#elif defined(_WIN32)
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!hp) {
        return false;
    }
    FILETIME ft_create, ft_exit, ft_kernel, ft_user;
    if (!GetProcessTimes(hp, &ft_create, &ft_exit, &ft_kernel, &ft_user)) {
        CloseHandle(hp);
        return false;
    }
    ULARGE_INTEGER ui;
    ui.LowPart = ft_create.dwLowDateTime;
    ui.HighPart = ft_create.dwHighDateTime;
    if (out_start_sec) {
        const uint64_t kEpochDiff = 116444736000000000ULL;
        *out_start_sec = (ui.QuadPart > kEpochDiff)
                             ? (int64_t)((ui.QuadPart - kEpochDiff) / 10000000ULL)
                             : 0;
    }
    if (out_comm && comm_cap > 0) {
        char img_path[MAX_PATH];
        DWORD img_len = (DWORD)sizeof(img_path);
        if (QueryFullProcessImageNameA(hp, 0, img_path, &img_len) && img_len > 0) {
            const char *base = strrchr(img_path, '\\');
            const char *fslash = strrchr(img_path, '/');
            if (fslash && (!base || fslash > base)) base = fslash;
            base = base ? (base + 1) : img_path;
            snprintf(out_comm, comm_cap, "%s", base);
            size_t clen = strlen(out_comm);
            if (clen > 4 && strcasecmp(out_comm + clen - 4, ".exe") == 0) {
                out_comm[clen - 4] = '\0';
            }
        }
    }
    CloseHandle(hp);
    return true;
#else
    char stat_path[64];
    snprintf(stat_path, sizeof(stat_path), "/proc/%d/stat", (int)pid);
    FILE *fp = fopen(stat_path, "r");
    if (!fp) return false;
    char buf[2048];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    if (n == 0) return false;
    buf[n] = '\0';

    char *lp = strchr(buf, '(');
    char *rp = strrchr(buf, ')');
    if (!lp || !rp || rp <= lp) return false;
    if (out_comm && comm_cap > 0) {
        size_t clen = (size_t)(rp - lp - 1);
        if (clen >= comm_cap) clen = comm_cap - 1;
        memcpy(out_comm, lp + 1, clen);
        out_comm[clen] = '\0';
    }

    const char *p = rp + 1;
    while (*p == ' ') p++;
    /* Skip 19 space-separated fields (fields 3..21) to reach field 22 (starttime). */
    for (int f = 0; f < 19; f++) {
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
        if (*p == '\0') return false;
    }
    char *endp = NULL;
    unsigned long long start_ticks = strtoull(p, &endp, 10);
    if (!endp || endp == p) return false;

    int64_t btime = 0;
    FILE *sfp = fopen("/proc/stat", "r");
    if (!sfp) return false;
    char line[512];
    while (fgets(line, sizeof(line), sfp)) {
        if (strncmp(line, "btime ", 6) == 0) {
            btime = strtoll(line + 6, NULL, 10);
            break;
        }
    }
    fclose(sfp);
    if (btime <= 0) return false;

    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) hz = 100;
    if (out_start_sec) {
        *out_start_sec = btime + (int64_t)(start_ticks / (unsigned long long)hz);
    }
    return true;
#endif
}

bool claude_pid_matches(pid_t pid, const char *proc_start_str, int64_t started_at_ms) {
    if (pid <= 1) return false;
    if (kill(pid, 0) != 0 && errno == ESRCH) return false;

    int64_t kp_sec = 0;
    if (!claude_pid_info(pid, &kp_sec, NULL, 0)) {
        return false;
    }

    if (proc_start_str && proc_start_str[0]) {
        int64_t utc_sec = 0, local_sec = 0;
        if (!claude_parse_proc_start(proc_start_str, &utc_sec, &local_sec)) {
            return false;
        }
        int64_t d_utc = kp_sec >= utc_sec ? (kp_sec - utc_sec) : (utc_sec - kp_sec);
        int64_t d_loc = kp_sec >= local_sec ? (kp_sec - local_sec) : (local_sec - kp_sec);
        return (d_utc <= 2 || d_loc <= 2);
    }

    if (started_at_ms > 0) {
        int64_t start_sec = started_at_ms / 1000;
        int64_t diff = kp_sec >= start_sec ? (kp_sec - start_sec) : (start_sec - kp_sec);
        return diff <= 5;
    }

    return true;
}

bool claude_pid_safe_to_signal(pid_t pid) {
#ifdef _WIN32
    if (pid <= 1 || pid == getpid()) return false;
#else
    if (pid <= 1 || pid == getpid() || pid == getppid()) return false;
#endif
    char comm[64] = {0};
    int64_t start_sec = 0;
    if (!claude_pid_info(pid, &start_sec, comm, sizeof(comm))) return false;
    /* Never signal the Electron Claude.app GUI host process or launchd */
    if (strcmp(comm, "Claude") == 0 || strcmp(comm, "launchd") == 0 ||
        strcmp(comm, "Electron") == 0) {
        return false;
    }
    return true;
}

static bool reg_ends_with_json(const char *name) {
    if (!name) return false;
    size_t len = strlen(name);
    return len > 5 && memcmp(name + len - 5, ".json", 5) == 0;
}

static const char *reg_normalize_status(const char *s) {
    if (!s || !s[0]) return "idle";
    if (strcmp(s, "busy") == 0) return "running";
    return s;
}

static bool reg_status_is_busy(const char *s) {
    return s && (strcmp(s, "running") == 0 ||
                 strcmp(s, "busy") == 0 ||
                 strcmp(s, "blocked") == 0);
}

static void reg_upsert_owner(ClaudeRegistry *reg, const ClaudeOwner *owner) {
    if (!reg || !owner || !owner->session_id[0]) return;
    for (size_t i = 0; i < reg->count; i++) {
        if (strcmp(reg->owners[i].session_id, owner->session_id) == 0) {
            /* Prefer running/busy/blocked over idle, or bg with explicit bg_id merged */
            if (owner->kind == CLAUDE_OWNER_BG && reg->owners[i].kind == CLAUDE_OWNER_INTERACTIVE) {
                /* Keep interactive PID if present, also attach bg_id */
                if (owner->bg_id[0] && !reg->owners[i].bg_id[0]) {
                    snprintf(reg->owners[i].bg_id, sizeof(reg->owners[i].bg_id), "%s", owner->bg_id);
                }
                if (reg_status_is_busy(owner->status)) {
                    snprintf(reg->owners[i].status, sizeof(reg->owners[i].status), "%s",
                             reg_normalize_status(owner->status));
                }
                return;
            }
            if (reg_status_is_busy(owner->status) ||
                owner->started_at_ms > reg->owners[i].started_at_ms) {
                reg->owners[i] = *owner;
                snprintf(reg->owners[i].status, sizeof(reg->owners[i].status), "%s",
                         reg_normalize_status(owner->status));
            }
            return;
        }
    }
    if (reg->count >= reg->cap) {
        size_t ncap = reg->cap ? reg->cap * 2 : 16;
        ClaudeOwner *no = (ClaudeOwner *)realloc(reg->owners, ncap * sizeof(ClaudeOwner));
        if (!no) return;
        reg->owners = no;
        reg->cap = ncap;
    }
    reg->owners[reg->count] = *owner;
    snprintf(reg->owners[reg->count].status, sizeof(reg->owners[reg->count].status), "%s",
             reg_normalize_status(owner->status));
    reg->count++;
}

bool claude_registry_scan_dir(const char *sessions_dir, bool verify_pids, ClaudeRegistry *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!sessions_dir || !sessions_dir[0]) return false;

    DIR *d = opendir(sessions_dir);
    if (!d) return (errno == ENOENT);

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        /* Strictly skip dotfiles, .key files, and any non-.json file without opening them */
        if (name[0] == '.' || !reg_ends_with_json(name)) continue;

        char path[PATH_MAX];
        int nw = snprintf(path, sizeof(path), "%s/%s", sessions_dir, name);
        if (nw <= 0 || (size_t)nw >= sizeof(path)) continue;

        struct stat st;
        if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 65536) {
            continue;
        }

        uint8_t *raw = NULL;
        size_t rlen = 0;
        if (!read_file_bounded(path, 65536, &raw, &rlen)) continue;
        yyjson_doc *doc = yyjson_read((const char *)raw, rlen, 0);
        free(raw);
        if (!doc) continue;

        yyjson_val *r = yyjson_doc_get_root(doc);
        if (r && yyjson_is_obj(r)) {
            int64_t pid64 = 0;
            const char *sid = reg_jstr(r, "sessionId");
            if (sid[0] && reg_jint64(r, "pid", &pid64) && pid64 > 1 && pid64 <= INT_MAX) {
                pid_t pid = (pid_t)pid64;
                int64_t started_at = 0;
                (void)reg_jint64(r, "startedAt", &started_at);

                char proc_start_buf[64] = {0};
                yyjson_val *psv = yyjson_obj_get(r, "procStart");
                if (psv && yyjson_is_str(psv)) {
                    snprintf(proc_start_buf, sizeof(proc_start_buf), "%s", yyjson_get_str(psv));
                } else if (psv && yyjson_is_num(psv)) {
                    snprintf(proc_start_buf, sizeof(proc_start_buf), "%lld",
                             (long long)yyjson_get_sint(psv));
                }

                if (!verify_pids || claude_pid_matches(pid, proc_start_buf, started_at)) {
                    ClaudeOwner ow;
                    memset(&ow, 0, sizeof(ow));
                    const char *kind_s = reg_jstr(r, "kind");
                    ow.kind = (strcmp(kind_s, "background") == 0)
                                  ? CLAUDE_OWNER_BG
                                  : CLAUDE_OWNER_INTERACTIVE;
                    snprintf(ow.session_id, sizeof(ow.session_id), "%s", sid);
                    snprintf(ow.bg_id, sizeof(ow.bg_id), "%s", reg_jstr(r, "id"));
                    snprintf(ow.cwd, sizeof(ow.cwd), "%s", reg_jstr(r, "cwd"));
                    snprintf(ow.entrypoint, sizeof(ow.entrypoint), "%s", reg_jstr(r, "entrypoint"));
                    const char *status_s = reg_jstr(r, "status");
                    if (!status_s[0]) status_s = reg_jstr(r, "state");
                    snprintf(ow.status, sizeof(ow.status), "%s", reg_normalize_status(status_s));
                    snprintf(ow.host_session_id, sizeof(ow.host_session_id), "%s",
                             reg_jstr(r, "hostSessionId"));
                    ow.pid = pid;
                    ow.started_at_ms = started_at;
                    int64_t u_sec = 0;
                    if (claude_parse_proc_start(proc_start_buf, &u_sec, NULL)) {
                        ow.proc_start_sec = u_sec;
                    }
                    reg_upsert_owner(out, &ow);
                }
            }
        }
        yyjson_doc_free(doc);
    }

    closedir(d);
    return true;
}

void claude_registry_merge_agents_json(ClaudeRegistry *reg, const char *json, size_t len) {
    if (!reg || !json || len == 0) return;
    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (root && yyjson_is_arr(root)) {
        size_t idx, max_i;
        yyjson_val *el;
        yyjson_arr_foreach(root, idx, max_i, el) {
            if (!yyjson_is_obj(el)) continue;
            const char *sid = reg_jstr(el, "sessionId");
            if (!sid[0]) continue;
            const char *aid = reg_jstr(el, "id");
            const char *kind_s = reg_jstr(el, "kind");
            int64_t pid64 = 0;
            bool has_pid = reg_jint64(el, "pid", &pid64);
            const char *st = reg_jstr(el, "state");
            if (!st[0]) st = reg_jstr(el, "status");

            ClaudeOwner ow;
            memset(&ow, 0, sizeof(ow));
            if (strcmp(kind_s, "background") == 0 || aid[0]) {
                ow.kind = CLAUDE_OWNER_BG;
            } else {
                ow.kind = CLAUDE_OWNER_INTERACTIVE;
            }
            snprintf(ow.session_id, sizeof(ow.session_id), "%s", sid);
            snprintf(ow.bg_id, sizeof(ow.bg_id), "%s", aid);
            snprintf(ow.cwd, sizeof(ow.cwd), "%s", reg_jstr(el, "cwd"));
            snprintf(ow.entrypoint, sizeof(ow.entrypoint), "%s", reg_jstr(el, "entrypoint"));
            snprintf(ow.status, sizeof(ow.status), "%s", reg_normalize_status(st));
            if (has_pid && pid64 > 1 && pid64 <= INT_MAX) ow.pid = (pid_t)pid64;
            reg_upsert_owner(reg, &ow);
        }
    }
    yyjson_doc_free(doc);
}

const ClaudeOwner *claude_registry_find(const ClaudeRegistry *reg, const char *session_id) {
    if (!reg || !session_id || !session_id[0]) return NULL;
    for (size_t i = 0; i < reg->count; i++) {
        if (strcmp(reg->owners[i].session_id, session_id) == 0) {
            return &reg->owners[i];
        }
    }
    return NULL;
}

static bool reg_subagent_tail_finished(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return true;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return true;
    }
    int64_t start = (int64_t)st.st_size - 16384;
    if (start < 0) start = 0;
    size_t want = (size_t)((int64_t)st.st_size - start);
    char *buf = (char *)malloc(want + 1u);
    if (!buf) {
        close(fd);
        return false;
    }
    ssize_t n = pread(fd, buf, want, (off_t)start);
    close(fd);
    if (n <= 0) {
        free(buf);
        return true;
    }
    buf[n] = '\0';

    bool finished = false;
    size_t pos = 0;
    size_t total = (size_t)n;
    while (pos < total) {
        const char *nl = (const char *)memchr(buf + pos, '\n', total - pos);
        size_t len = nl ? (size_t)(nl - (buf + pos)) : (total - pos);
        if (len > 2u) {
            yyjson_doc *doc = yyjson_read(buf + pos, len, 0);
            if (doc) {
                yyjson_val *r = yyjson_doc_get_root(doc);
                const char *rt = reg_jstr(r, "type");
                if (strcmp(rt, "user") == 0) {
                    finished = false;
                } else if (strcmp(rt, "assistant") == 0) {
                    yyjson_val *msg = yyjson_obj_get(r, "message");
                    const char *sr = reg_jstr(msg, "stop_reason");
                    finished = (strcmp(sr, "end_turn") == 0 || strcmp(sr, "stop_sequence") == 0);
                } else if (strcmp(rt, "system") == 0) {
                    const char *sub = reg_jstr(r, "subtype");
                    if (strcmp(sub, "turn_duration") == 0 || strcmp(sub, "stop_hook_summary") == 0) {
                        finished = true;
                    }
                } else if (strcmp(rt, "result") == 0) {
                    finished = true;
                }
                yyjson_doc_free(doc);
            }
        }
        if (!nl) break;
        pos = (size_t)(nl - buf) + 1u;
    }
    free(buf);
    return finished;
}

static bool reg_scan_subagents_active(const char *dir, int64_t owner_started_sec,
                                      int64_t now_sec, int depth) {
    if (depth > 8) return false;
    DIR *d = opendir(dir);
    if (!d) return false;
    bool active = false;
    struct dirent *ent;
    while (!active && (ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (name[0] == '.') continue;
        char full[PATH_MAX];
        int nw = snprintf(full, sizeof(full), "%s/%s", dir, name);
        if (nw <= 0 || (size_t)nw >= sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0 || S_ISLNK(st.st_mode)) continue;
        if (S_ISDIR(st.st_mode)) {
            if (reg_scan_subagents_active(full, owner_started_sec, now_sec, depth + 1)) {
                active = true;
            }
            continue;
        }
        size_t nlen = strlen(name);
        if (!S_ISREG(st.st_mode) || st.st_size <= 0 || nlen <= 12u ||
            strncmp(name, "agent-", 6) != 0 || strcmp(name + nlen - 6, ".jsonl") != 0) {
            continue;
        }
        int64_t mtime_sec = STAT_MTIME_SEC(st);
        if (owner_started_sec > 0 && mtime_sec + 5 < owner_started_sec) continue;
        if (mtime_sec > now_sec + 60) continue;
        int64_t age = now_sec - mtime_sec;
        if (age > 300) continue;
        if (age <= 15) {
            if (!reg_subagent_tail_finished(full)) {
                active = true;
            }
        } else if (!reg_subagent_tail_finished(full)) {
            active = true;
        }
    }
    closedir(d);
    return active;
}

bool claude_session_has_active_helpers(const char *session_jsonl_path,
                                       int64_t owner_started_sec,
                                       int64_t now_sec) {
    if (!session_jsonl_path || !session_jsonl_path[0]) return false;
    size_t plen = strlen(session_jsonl_path);
    if (plen <= 6u || strcmp(session_jsonl_path + plen - 6, ".jsonl") != 0) return false;
    char sub_dir[PATH_MAX];
    int nw = snprintf(sub_dir, sizeof(sub_dir), "%.*s/subagents",
                      (int)(plen - 6u), session_jsonl_path);
    if (nw <= 0 || (size_t)nw >= sizeof(sub_dir)) return false;
    if (now_sec <= 0) now_sec = (int64_t)time(NULL);
    return reg_scan_subagents_active(sub_dir, owner_started_sec, now_sec, 0);
}

ClaudeHandoffAction claude_decide_handoff(const ClaudeOwner *owner, bool takeover) {
    if (!owner || owner->kind == CLAUDE_OWNER_NONE || owner->kind == CLAUDE_OWNER_SELF) {
        return CLAUDE_HANDOFF_PROCEED;
    }
    bool is_idle = (strcmp(owner->status, "idle") == 0) && !owner->has_active_helpers;
    if (owner->kind == CLAUDE_OWNER_BG) {
        if (is_idle || takeover) return CLAUDE_HANDOFF_STOP_BG;
        return CLAUDE_HANDOFF_OWNER_BUSY;
    }
    /* CLAUDE_OWNER_INTERACTIVE */
    bool is_desktop = (strcmp(owner->entrypoint, "claude-desktop") == 0);
    if (is_desktop && is_idle) {
        return CLAUDE_HANDOFF_STOP_DESKTOP_CHILD;
    }
    if (takeover) {
        return CLAUDE_HANDOFF_FORCE_TAKEOVER;
    }
    return CLAUDE_HANDOFF_OWNER_BUSY;
}

void claude_registry_free(ClaudeRegistry *reg) {
    if (!reg) return;
    free(reg->owners);
    memset(reg, 0, sizeof(*reg));
}
