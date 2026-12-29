#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

#include "md_platform_internal.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <string>
#include <sys/socket.h>
#include <sys/spawn.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char **environ;

static void copy_cstr(char *dst, size_t dst_cap, const char *src) {
    if (!dst || dst_cap == 0u) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = std::strlen(src);
    if (n >= dst_cap) {
        n = dst_cap - 1u;
    }
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

static void copy_nsstring(char *dst, size_t dst_cap, NSString *str) {
    if (!dst || dst_cap == 0u) {
        return;
    }
    if (!str) {
        dst[0] = '\0';
        return;
    }
    const char *utf8 = str.UTF8String;
    copy_cstr(dst, dst_cap, utf8 ? utf8 : "");
}

static bool equals_ci(const char *a, const char *b) {
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        if (std::tolower((unsigned char)*a) != std::tolower((unsigned char)*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return (*a == '\0' && *b == '\0');
}

static bool contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || *needle == '\0') {
        return false;
    }
    size_t hlen = std::strlen(haystack);
    size_t nlen = std::strlen(needle);
    if (nlen > hlen) {
        return false;
    }
    for (size_t i = 0u; i + nlen <= hlen; ++i) {
        bool match = true;
        for (size_t j = 0u; j < nlen; ++j) {
            if (std::tolower((unsigned char)haystack[i + j]) !=
                std::tolower((unsigned char)needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

static int normalize_fd_above_stdio(int fd) {
    if (fd > STDERR_FILENO) {
        return fd;
    }
    int moved = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    close(fd);
    return moved;
}

static pid_t waitpid_eintr_safe(pid_t pid, int *status, int options) {
    pid_t w = -1;
    do {
        w = waitpid(pid, status, options);
    } while (w < 0 && errno == EINTR);
    return w;
}

static MdStatus run_tool_bounded_impl(const char *exec_path,
                                      char *const argv[],
                                      uint32_t timeout_ms,
                                      bool merge_stderr,
                                      char *out_buf,
                                      size_t out_cap,
                                      size_t *out_len,
                                      int *out_exit_code) {
    if (!exec_path || !argv || !out_buf || out_cap == 0u) {
        return MD_ERR_INVALID_ARG;
    }
    out_buf[0] = '\0';
    if (out_len) *out_len = 0u;
    if (out_exit_code) *out_exit_code = -1;
    if (access(exec_path, X_OK) != 0) {
        return MD_ERR_IO;
    }

    int pipefd[2] = {-1, -1};
    if (pipe(pipefd) != 0) {
        return MD_ERR_IO;
    }
    if (fcntl(pipefd[0], F_SETFD, FD_CLOEXEC) != 0 ||
        fcntl(pipefd[1], F_SETFD, FD_CLOEXEC) != 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return MD_ERR_IO;
    }

    pipefd[0] = normalize_fd_above_stdio(pipefd[0]);
    pipefd[1] = normalize_fd_above_stdio(pipefd[1]);
    if (pipefd[0] < 0 || pipefd[1] < 0) {
        if (pipefd[0] >= 0) close(pipefd[0]);
        if (pipefd[1] >= 0) close(pipefd[1]);
        return MD_ERR_IO;
    }

    int fl = fcntl(pipefd[0], F_GETFL, 0);
    if (fl < 0 || fcntl(pipefd[0], F_SETFL, fl | O_NONBLOCK) != 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return MD_ERR_IO;
    }

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return MD_ERR_NOMEM;
    }
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        close(pipefd[0]);
        close(pipefd[1]);
        return MD_ERR_NOMEM;
    }

    int fa_err = 0;
    fa_err |= posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    fa_err |= posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    if (merge_stderr) {
        fa_err |= posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
    } else {
        fa_err |= posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }
    fa_err |= posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    fa_err |= posix_spawn_file_actions_addclose(&actions, pipefd[1]);
    fa_err |= posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);

    if (fa_err != 0) {
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
        close(pipefd[0]);
        close(pipefd[1]);
        return MD_ERR_IO;
    }

    uint64_t deadline_us = md_now_us() + (uint64_t)timeout_ms * 1000u;
    pid_t pid = -1;
    int spawn_err = posix_spawn(&pid, exec_path, &actions, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    close(pipefd[1]);

    if (spawn_err != 0 || pid <= 0) {
        close(pipefd[0]);
        return MD_ERR_IO;
    }

    size_t total = 0u;
    bool eof = false;
    bool timed_out = false;

    while (!eof) {
        uint64_t now = md_now_us();
        if (now >= deadline_us) {
            timed_out = true;
            break;
        }
        int wait_ms = (int)std::min<uint64_t>(50u, (deadline_us - now + 999u) / 1000u);
        struct pollfd pfd;
        pfd.fd = pipefd[0];
        pfd.events = POLLIN | POLLHUP;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if ((pfd.revents & (POLLIN | POLLHUP)) != 0) {
            for (;;) {
                if (md_now_us() >= deadline_us) {
                    timed_out = true;
                    break;
                }
                char discard[512];
                ssize_t n = 0;
                if (total + 1u < out_cap) {
                    n = read(pipefd[0], out_buf + total, out_cap - 1u - total);
                } else {
                    n = read(pipefd[0], discard, sizeof(discard));
                }
                if (n > 0) {
                    if (total + 1u < out_cap) {
                        size_t avail = out_cap - 1u - total;
                        total += std::min((size_t)n, avail);
                    }
                } else if (n == 0) {
                    eof = true;
                    break;
                } else {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    eof = true;
                    break;
                }
            }
            if (timed_out) break;
        }
    }

    close(pipefd[0]);
    out_buf[total] = '\0';
    if (out_len) *out_len = total;

    int status = 0;
    bool reaped = false;
    bool wait_error = false;
    while (!timed_out) {
        pid_t w = waitpid_eintr_safe(pid, &status, WNOHANG);
        if (w == pid) {
            reaped = true;
            break;
        }
        if (w < 0) {
            wait_error = true;
            break;
        }
        uint64_t now = md_now_us();
        if (now >= deadline_us) {
            timed_out = true;
            break;
        }
        uint64_t rem_us = deadline_us - now;
        usleep((useconds_t)std::min<uint64_t>(rem_us, 10000u));
    }

    if (!reaped && !wait_error) {
        (void)kill(pid, SIGKILL);
        if (waitpid_eintr_safe(pid, &status, 0) != pid) {
            wait_error = true;
        }
    }

    if (wait_error) {
        return MD_ERR_IO;
    }
    if (out_exit_code && WIFEXITED(status)) {
        *out_exit_code = WEXITSTATUS(status);
    }
    return timed_out ? MD_ERR_TIMEOUT : MD_OK;
}

MdStatus md_macos_run_tool_bounded(const char *exec_path,
                                   char *const argv[],
                                   uint32_t timeout_ms,
                                   char *out_buf,
                                   size_t out_cap,
                                   size_t *out_len,
                                   int *out_exit_code) {
    return run_tool_bounded_impl(
        exec_path, argv, timeout_ms, false, out_buf, out_cap, out_len, out_exit_code);
}

MdStatus md_macos_run_tool_bounded_merged(const char *exec_path,
                                          char *const argv[],
                                          uint32_t timeout_ms,
                                          char *out_buf,
                                          size_t out_cap,
                                          size_t *out_len,
                                          int *out_exit_code) {
    return run_tool_bounded_impl(
        exec_path, argv, timeout_ms, true, out_buf, out_cap, out_len, out_exit_code);
}

static bool is_coding_app_name(const char *app_name) {
    static const char *const kCodingApps[] = {
        "Antigravity", "Cursor", "Ghostty", "iTerm2", "iTerm", "Terminal",
        "Warp", "Visual Studio Code", "Code", "VSCodium", "Xcode", "Claude",
        "Slack", "Google Chrome", "Chrome", "Safari", "Arc", "Firefox",
        "Zed", "WezTerm", "Alacritty", "kitty", "Linear"
    };
    for (size_t i = 0u; i < sizeof(kCodingApps) / sizeof(kCodingApps[0]); ++i) {
        if (equals_ci(app_name, kCodingApps[i])) {
            return true;
        }
    }
    return contains_ci(app_name, "Antigravity") ||
           contains_ci(app_name, "Cursor") ||
           contains_ci(app_name, "Code") ||
           contains_ci(app_name, "Terminal") ||
           contains_ci(app_name, "Claude");
}

static bool is_excluded_system_owner(const char *app_name) {
    static const char *const kExcluded[] = {
        "Window Server", "Dock", "Control Center", "Notification Center",
        "Spotlight", "Wallpaper", "SystemUIServer", "FastControl", "fastcontrol"
    };
    for (size_t i = 0u; i < sizeof(kExcluded) / sizeof(kExcluded[0]); ++i) {
        if (equals_ci(app_name, kExcluded[i])) {
            return true;
        }
    }
    return false;
}

MdStatus md_macos_list_windows(MdWindowList *out_list) {
    if (!out_list) {
        return MD_ERR_INVALID_ARG;
    }
    std::memset(out_list, 0, sizeof(*out_list));

    CGRect main_bounds = CGDisplayBounds(CGMainDisplayID());
    out_list->display_width = (uint16_t)std::min(65535.0, std::max(1.0, main_bounds.size.width));
    out_list->display_height = (uint16_t)std::min(65535.0, std::max(1.0, main_bounds.size.height));

    @autoreleasepool {
        pid_t front_pid = 0;
        NSRunningApplication *front_app = [[NSWorkspace sharedWorkspace] frontmostApplication];
        if (front_app != nil) {
            front_pid = front_app.processIdentifier;
        }

        CFArrayRef raw_list = CGWindowListCopyWindowInfo(
            kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
            kCGNullWindowID);
        if (!raw_list) {
            return MD_OK;
        }

        NSArray *windows = CFBridgingRelease(raw_list);
        std::vector<MdWindowInfo> coding;
        std::vector<MdWindowInfo> other;
        bool marked_focused = false;

        for (NSDictionary *info in windows) {
            NSNumber *layer_num = info[(id)kCGWindowLayer];
            if (!layer_num || layer_num.intValue != 0) continue;
            NSNumber *alpha_num = info[(id)kCGWindowAlpha];
            if (alpha_num && alpha_num.doubleValue <= 0.01) continue;

            CGRect bounds = CGRectZero;
            CFDictionaryRef bdict = (__bridge CFDictionaryRef)info[(id)kCGWindowBounds];
            if (!bdict || !CGRectMakeWithDictionaryRepresentation(bdict, &bounds)) continue;
            if (bounds.size.width < 80.0 || bounds.size.height < 60.0) continue;

            NSString *owner = info[(id)kCGWindowOwnerName];
            if (!owner || owner.length == 0u) continue;
            const char *owner_c = owner.UTF8String;
            if (!owner_c || is_excluded_system_owner(owner_c)) continue;

            NSNumber *wid_num = info[(id)kCGWindowNumber];
            NSNumber *pid_num = info[(id)kCGWindowOwnerPID];
            if (!wid_num || !pid_num) continue;

            MdWindowInfo item;
            std::memset(&item, 0, sizeof(item));
            item.window_id = wid_num.unsignedIntValue;
            item.pid = pid_num.intValue;
            item.x = (int32_t)std::llround(bounds.origin.x);
            item.y = (int32_t)std::llround(bounds.origin.y);
            item.width = (uint16_t)std::min(65535.0, bounds.size.width);
            item.height = (uint16_t)std::min(65535.0, bounds.size.height);
            item.is_onscreen = 1u;
            item.is_coding_app = is_coding_app_name(owner_c) ? 1u : 0u;
            copy_cstr(item.app_name, sizeof(item.app_name), owner_c);

            NSString *title = info[(id)kCGWindowName];
            if (title && title.length > 0u) {
                copy_nsstring(item.title, sizeof(item.title), title);
            } else {
                copy_cstr(item.title, sizeof(item.title), owner_c);
            }

            if (!marked_focused && front_pid > 0 && item.pid == (int32_t)front_pid) {
                item.is_focused = 1u;
                out_list->active_window_id = item.window_id;
                marked_focused = true;
            }

            if (item.is_coding_app) {
                coding.push_back(item);
            } else {
                other.push_back(item);
            }
        }

        size_t out_idx = 0u;
        for (size_t i = 0u; i < coding.size() && out_idx < MD_MAX_WINDOWS; ++i) {
            out_list->items[out_idx++] = coding[i];
        }
        for (size_t i = 0u; i < other.size() && out_idx < MD_MAX_WINDOWS; ++i) {
            out_list->items[out_idx++] = other[i];
        }
        out_list->count = (uint16_t)out_idx;
    }

    return MD_OK;
}

MdStatus md_macos_focus_window(uint32_t window_id) {
    if (window_id == 0u) {
        return MD_ERR_INVALID_ARG;
    }

    pid_t target_pid = 0;
    CGRect target_bounds = CGRectZero;
    char target_title[MD_MAX_TITLE_LEN];
    target_title[0] = '\0';

    @autoreleasepool {
        CFArrayRef arr = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow,
                                                    (CGWindowID)window_id);
        if (!arr) {
            return MD_ERR_IO;
        }
        NSArray *list = CFBridgingRelease(arr);
        if (list.count == 0u) {
            return MD_ERR_INVALID_ARG;
        }
        NSDictionary *info = list.firstObject;
        NSNumber *pid_num = info[(id)kCGWindowOwnerPID];
        if (!pid_num) {
            return MD_ERR_IO;
        }
        target_pid = (pid_t)pid_num.intValue;
        CFDictionaryRef bdict = (__bridge CFDictionaryRef)info[(id)kCGWindowBounds];
        if (bdict) {
            CGRectMakeWithDictionaryRepresentation(bdict, &target_bounds);
        }
        NSString *title = info[(id)kCGWindowName];
        if (title) {
            copy_nsstring(target_title, sizeof(target_title), title);
        }

        NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:target_pid];
        if (app != nil) {
            [app activateWithOptions:NSApplicationActivateAllWindows];
        }
    }

    if (target_pid <= 0 || !AXIsProcessTrusted()) {
        return MD_OK;
    }

    @autoreleasepool {
        AXUIElementRef app_el = AXUIElementCreateApplication(target_pid);
        if (!app_el) {
            return MD_OK;
        }

        CFTypeRef win_val = NULL;
        if (AXUIElementCopyAttributeValue(app_el, kAXWindowsAttribute, &win_val) == kAXErrorSuccess &&
            win_val && CFGetTypeID(win_val) == CFArrayGetTypeID()) {
            CFArrayRef ax_windows = (CFArrayRef)win_val;
            CFIndex count = CFArrayGetCount(ax_windows);
            AXUIElementRef best = NULL;

            for (CFIndex i = 0; i < count; ++i) {
                AXUIElementRef w = (AXUIElementRef)CFArrayGetValueAtIndex(ax_windows, i);
                if (!w) continue;
                bool title_match = false;
                if (target_title[0] != '\0') {
                    CFTypeRef tval = NULL;
                    if (AXUIElementCopyAttributeValue(w, kAXTitleAttribute, &tval) == kAXErrorSuccess && tval) {
                        if (CFGetTypeID(tval) == CFStringGetTypeID()) {
                            NSString *s = (__bridge NSString *)tval;
                            if (s.UTF8String && std::strcmp(s.UTF8String, target_title) == 0) {
                                title_match = true;
                            }
                        }
                        CFRelease(tval);
                    }
                }

                bool geom_match = false;
                CFTypeRef pos_val = NULL;
                CFTypeRef size_val = NULL;
                if (AXUIElementCopyAttributeValue(w, kAXPositionAttribute, &pos_val) == kAXErrorSuccess &&
                    AXUIElementCopyAttributeValue(w, kAXSizeAttribute, &size_val) == kAXErrorSuccess &&
                    pos_val && size_val) {
                    CGPoint p = CGPointZero;
                    CGSize sz = CGSizeZero;
                    if (AXValueGetValue((AXValueRef)pos_val, (AXValueType)kAXValueCGPointType, &p) &&
                        AXValueGetValue((AXValueRef)size_val, (AXValueType)kAXValueCGSizeType, &sz)) {
                        if (std::fabs(p.x - target_bounds.origin.x) <= 4.0 &&
                            std::fabs(p.y - target_bounds.origin.y) <= 4.0 &&
                            std::fabs(sz.width - target_bounds.size.width) <= 4.0 &&
                            std::fabs(sz.height - target_bounds.size.height) <= 4.0) {
                            geom_match = true;
                        }
                    }
                }
                if (pos_val) CFRelease(pos_val);
                if (size_val) CFRelease(size_val);

                if (geom_match || title_match) {
                    best = w;
                    if (geom_match) break;
                }
            }

            if (!best && count > 0) {
                best = (AXUIElementRef)CFArrayGetValueAtIndex(ax_windows, 0);
            }
            if (best) {
                AXUIElementSetAttributeValue(best, kAXMainAttribute, kCFBooleanTrue);
                AXUIElementPerformAction(best, kAXRaiseAction);
            }
        }
        if (win_val) CFRelease(win_val);
        CFRelease(app_el);
    }
    return MD_OK;
}

/* --- Dormant Freefall Voice/Text Bridge (Unified ~/.fastcontrol Paths, Zero Python STT) --- */

static pthread_mutex_t g_freefall_mu = PTHREAD_MUTEX_INITIALIZER;
static pid_t g_freefall_pid = -1;
static std::vector<pid_t> g_unreaped_pids;

static void reap_unreaped_locked(void) {
    size_t keep = 0u;
    for (size_t i = 0u; i < g_unreaped_pids.size(); ++i) {
        int st = 0;
        pid_t w = waitpid_eintr_safe(g_unreaped_pids[i], &st, WNOHANG);
        if (w == 0) {
            g_unreaped_pids[keep++] = g_unreaped_pids[i];
        }
    }
    g_unreaped_pids.resize(keep);
}

static bool resolve_fastcontrol_dir(char *out_dir, size_t cap) {
    const char *fc_home = std::getenv("FASTCONTROL_HOME");
    if (fc_home && fc_home[0] != '\0') {
        int n = std::snprintf(out_dir, cap, "%s", fc_home);
        return (n > 0 && (size_t)n < cap);
    }
    const char *home = std::getenv("HOME");
    if (!home || home[0] == '\0') {
        return false;
    }
    int n = std::snprintf(out_dir, cap, "%s/.fastcontrol", home);
    return (n > 0 && (size_t)n < cap);
}

static bool resolve_freefall_paths(char *out_python,
                                   size_t py_cap,
                                   char *out_script,
                                   size_t script_cap) {
    const char *home = std::getenv("HOME");
    if (!home || home[0] == '\0') {
        return false;
    }

    char py_cand[512];
    bool found_py = false;
    const char *env_py = std::getenv("FASTCONTROL_FREEFALL_PYTHON");
    if (env_py && env_py[0] != '\0' && access(env_py, X_OK) == 0) {
        copy_cstr(out_python, py_cap, env_py);
        found_py = true;
    }
    if (!found_py) {
        static const char *const kRelVenvs[] = {
            ".fastcontrol/freefall/.venv/bin/python",
            ".local/share/freefall/.venv/bin/python",
            "dev/projects/freefall/.venv/bin/python",
        };
        for (size_t i = 0u; i < sizeof(kRelVenvs) / sizeof(kRelVenvs[0]); ++i) {
            int n = std::snprintf(py_cand, sizeof(py_cand), "%s/%s", home, kRelVenvs[i]);
            if (n > 0 && (size_t)n < sizeof(py_cand) && access(py_cand, X_OK) == 0) {
                copy_cstr(out_python, py_cap, py_cand);
                found_py = true;
                break;
            }
        }
    }
    if (!found_py) {
        const char *path_env = std::getenv("PATH");
        if (path_env && path_env[0] != '\0') {
            const char *p = path_env;
            while (*p != '\0' && !found_py) {
                const char *colon = std::strchr(p, ':');
                size_t dlen = colon ? (size_t)(colon - p) : std::strlen(p);
                if (dlen > 0u && dlen < 440u) {
                    char ff_bin[512];
                    int n = std::snprintf(ff_bin, sizeof(ff_bin), "%.*s/freefall", (int)dlen, p);
                    if (n > 0 && (size_t)n < sizeof(ff_bin) && access(ff_bin, X_OK) == 0) {
                        char resolved[PATH_MAX];
                        const char *target = realpath(ff_bin, resolved) ? resolved : ff_bin;
                        const char *slash = std::strrchr(target, '/');
                        if (slash && slash > target) {
                            size_t dir_len = (size_t)(slash - target);
                            static const char *const kPyNames[] = { "python", "python3" };
                            for (size_t k = 0u; k < 2u; ++k) {
                                int pn = std::snprintf(py_cand, sizeof(py_cand), "%.*s/%s",
                                                       (int)dir_len, target, kPyNames[k]);
                                if (pn > 0 && (size_t)pn < sizeof(py_cand) && access(py_cand, X_OK) == 0) {
                                    copy_cstr(out_python, py_cap, py_cand);
                                    found_py = true;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (!colon) break;
                p = colon + 1;
            }
        }
    }
    if (!found_py) {
        return false;
    }

    @autoreleasepool {
        NSString *res_path = [[NSBundle mainBundle] pathForResource:@"freefall_bridge" ofType:@"py"];
        if (res_path != nil && access(res_path.UTF8String, R_OK) == 0) {
            copy_nsstring(out_script, script_cap, res_path);
            return true;
        }
    }

    char exe_buf[512];
    uint32_t exe_sz = (uint32_t)sizeof(exe_buf);
    if (_NSGetExecutablePath(exe_buf, &exe_sz) == 0) {
        char *slash = std::strrchr(exe_buf, '/');
        if (slash) {
            *slash = '\0';
            char sib[640];
            std::snprintf(sib, sizeof(sib), "%s/freefall_bridge.py", exe_buf);
            if (access(sib, R_OK) == 0) {
                copy_cstr(out_script, script_cap, sib);
                return true;
            }
            std::snprintf(sib, sizeof(sib), "%s/../Resources/freefall_bridge.py", exe_buf);
            if (access(sib, R_OK) == 0) {
                copy_cstr(out_script, script_cap, sib);
                return true;
            }
        }
    }

    char sc_home[512];
    std::snprintf(sc_home, sizeof(sc_home), "%s/.fastcontrol/freefall_bridge.py", home);
    if (access(sc_home, R_OK) == 0) {
        copy_cstr(out_script, script_cap, sc_home);
        return true;
    }

    char sc_cand[512];
    std::snprintf(sc_cand, sizeof(sc_cand), "%s/dev/projects/fastcontrol/scripts/freefall_bridge.py", home);
    if (access(sc_cand, R_OK) == 0) {
        copy_cstr(out_script, script_cap, sc_cand);
        return true;
    }
    return false;
}

static void *freefall_reaper_main(void *arg) {
    pid_t pid = (pid_t)(intptr_t)arg;
    int status = 0;
    (void)waitpid_eintr_safe(pid, &status, 0);
    pthread_mutex_lock(&g_freefall_mu);
    if (g_freefall_pid == pid) {
        g_freefall_pid = -1;
    }
    reap_unreaped_locked();
    pthread_mutex_unlock(&g_freefall_mu);
    return NULL;
}

static RelayStatus spawn_freefall_detached(const char *python_path,
                                           char *const argv[],
                                           bool track_pid) {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        return STATUS_ERR_NOMEM;
    }
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        return STATUS_ERR_NOMEM;
    }

    int err = 0;
    err |= posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    err |= posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    err |= posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    err |= posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
    if (err != 0) {
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
        return STATUS_ERR_IO;
    }

    pid_t pid = -1;
    int sp = posix_spawn(&pid, python_path, &actions, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if (sp != 0 || pid <= 0) {
        return STATUS_ERR_IO;
    }

    pthread_mutex_lock(&g_freefall_mu);
    reap_unreaped_locked();
    if (track_pid) {
        g_freefall_pid = pid;
    }
    pthread_mutex_unlock(&g_freefall_mu);

    pthread_t reaper;
    pthread_attr_t tattr;
    bool spawned_reaper = false;
    if (pthread_attr_init(&tattr) == 0) {
        (void)pthread_attr_setdetachstate(&tattr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&reaper, &tattr, freefall_reaper_main, (void *)(intptr_t)pid) == 0) {
            spawned_reaper = true;
        }
        pthread_attr_destroy(&tattr);
    }
    if (!spawned_reaper) {
        /* Guarantee zero zombie PIDs if pthread_create failed. */
        pthread_mutex_lock(&g_freefall_mu);
        g_unreaped_pids.push_back(pid);
        pthread_mutex_unlock(&g_freefall_mu);
    }
    return STATUS_OK;
}

static bool send_freefall_daemon_json(const char *op, const char *task_utf8, size_t task_len) {
    char fc_dir[512];
    if (!op || !resolve_fastcontrol_dir(fc_dir, sizeof(fc_dir))) {
        return false;
    }
    struct sockaddr_un addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    int n = std::snprintf(addr.sun_path,
                          sizeof(addr.sun_path),
                          "%s/freefall_daemon.sock",
                          fc_dir);
    if (n <= 0 || (size_t)n >= sizeof(addr.sun_path)) {
        return false;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 250000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    std::string body;
    body.reserve(task_len + 64u);
    body += "{\"op\":\"";
    body += op;
    body += "\"";
    if (task_utf8 != NULL && task_len > 0u) {
        body += ",\"task\":\"";
        for (size_t i = 0u; i < task_len; ++i) {
            unsigned char c = (unsigned char)task_utf8[i];
            if (c == '"' || c == '\\') {
                body.push_back('\\');
                body.push_back((char)c);
            } else if (c == '\n' || c == '\r' || c == '\t') {
                body.push_back(' ');
            } else if (c >= 0x20u) {
                body.push_back((char)c);
            }
        }
        body += "\"";
    }
    body += "}\n";

    size_t sent = 0u;
    bool ok = true;
    while (sent < body.size()) {
        ssize_t w = send(fd, body.data() + sent, body.size() - sent, 0);
        if (w <= 0) {
            ok = false;
            break;
        }
        sent += (size_t)w;
    }
    if (ok) {
        char resp[128];
        ssize_t r = recv(fd, resp, sizeof(resp) - 1u, 0);
        if (r > 0) {
            resp[r] = '\0';
            ok = (std::strstr(resp, "\"ok\": true") != NULL || std::strstr(resp, "\"ok\":true") != NULL);
        } else {
            ok = false;
        }
    }
    close(fd);
    return ok;
}

bool host_freefall_available(void) {
    char py[512];
    char sc[512];
    return resolve_freefall_paths(py, sizeof(py), sc, sizeof(sc));
}

void host_freefall_status(
    char *out_provider,
    size_t prov_cap,
    bool *out_running,
    char *out_state,
    size_t st_cap,
    char *out_detail,
    size_t det_cap
) {
    if (out_provider && prov_cap > 0u) copy_cstr(out_provider, prov_cap, "chatgpt:");
    if (out_running) *out_running = false;
    if (out_state && st_cap > 0u) copy_cstr(out_state, st_cap, "idle");
    if (out_detail && det_cap > 0u) copy_cstr(out_detail, det_cap, "Ready For Voice Or Text Command");

    const char *home = std::getenv("HOME");
    char fc_dir[512];
    if (!home || !home[0] || !resolve_fastcontrol_dir(fc_dir, sizeof(fc_dir))) {
        return;
    }

    @autoreleasepool {
        NSString *cfg_path = [NSString stringWithFormat:@"%s/.config/freefall/config.toml", home];
        NSString *cfg_txt = [NSString stringWithContentsOfFile:cfg_path
                                                      encoding:NSUTF8StringEncoding
                                                         error:nil];
        if (cfg_txt != nil) {
            NSArray<NSString *> *lines = [cfg_txt componentsSeparatedByCharactersInSet:
                                          [NSCharacterSet newlineCharacterSet]];
            for (NSString *raw_line in lines) {
                NSString *line = [raw_line stringByTrimmingCharactersInSet:
                                  [NSCharacterSet whitespaceCharacterSet]];
                if ([line hasPrefix:@"provider"]) {
                    NSRange eq = [line rangeOfString:@"="];
                    if (eq.location != NSNotFound) {
                        NSString *rhs = [[line substringFromIndex:eq.location + 1]
                            stringByTrimmingCharactersInSet:
                            [NSCharacterSet characterSetWithCharactersInString:@" \t\"'"]];
                        if (rhs.length > 0 && out_provider && prov_cap > 0u) {
                            copy_nsstring(out_provider, prov_cap, rhs);
                        }
                    }
                    break;
                }
            }
        }

        NSString *st_path = [NSString stringWithFormat:@"%s/freefall_status.json", fc_dir];
        NSData *st_data = [NSData dataWithContentsOfFile:st_path];
        if (st_data != nil && st_data.length > 0) {
            id obj = [NSJSONSerialization JSONObjectWithData:st_data options:0 error:nil];
            if ([obj isKindOfClass:[NSDictionary class]]) {
                NSDictionary *d = (NSDictionary *)obj;
                NSString *state = d[@"state"];
                NSString *detail = d[@"detail"];
                if ([state isKindOfClass:[NSString class]] && state.length > 0) {
                    if (out_state && st_cap > 0u) copy_nsstring(out_state, st_cap, state);
                    if (out_running) *out_running = [state isEqualToString:@"running"];
                }
                if ([detail isKindOfClass:[NSString class]] && detail.length > 0 && out_detail && det_cap > 0u) {
                    copy_nsstring(out_detail, det_cap, detail);
                }
            }
        }
    }
}

RelayStatus host_freefall_run_task(const char *utf8, size_t len) {
    if (!utf8 || len == 0u || len > 4096u) {
        return STATUS_ERR_INVALID;
    }
    if (send_freefall_daemon_json("enqueue", utf8, len)) {
        return STATUS_OK;
    }
    char py_path[512];
    char script_path[512];
    if (!resolve_freefall_paths(py_path, sizeof(py_path), script_path, sizeof(script_path))) {
        return STATUS_ERR_UNSUPPORTED;
    }
    char task_buf[4097];
    std::memcpy(task_buf, utf8, len);
    task_buf[len] = '\0';

    char *argv[] = {
        py_path,
        script_path,
        (char *)"--task",
        task_buf,
        NULL
    };
    return spawn_freefall_detached(py_path, argv, false);
}

RelayStatus host_freefall_stop(void) {
    /*
     * NEVER spawn Python during stop/shutdown: only send non-blocking AF_UNIX "stop"
     * if daemon socket already exists, and SIGTERM any tracked child PID.
     */
    (void)send_freefall_daemon_json("stop", NULL, 0u);
    pthread_mutex_lock(&g_freefall_mu);
    pid_t prev = g_freefall_pid;
    g_freefall_pid = -1;
    reap_unreaped_locked();
    pthread_mutex_unlock(&g_freefall_mu);
    if (prev > 1) {
        (void)kill(prev, SIGTERM);
    }
    return STATUS_OK;
}

RelayStatus host_freefall_set_provider(const char *utf8, size_t len) {
    if (!utf8 || len == 0u || len > 96u) {
        return STATUS_ERR_INVALID;
    }
    for (size_t i = 0u; i < len; ++i) {
        unsigned char c = (unsigned char)utf8[i];
        bool ok = (std::isalnum(c) != 0) || c == ':' || c == '-' || c == '_' || c == '.' || c == '/';
        if (!ok) {
            return STATUS_ERR_INVALID;
        }
    }
    char py_path[512];
    char script_path[512];
    if (!resolve_freefall_paths(py_path, sizeof(py_path), script_path, sizeof(script_path))) {
        return STATUS_ERR_UNSUPPORTED;
    }
    char spec_buf[97];
    std::memcpy(spec_buf, utf8, len);
    spec_buf[len] = '\0';

    char *argv[] = {
        py_path,
        script_path,
        (char *)"--set-provider",
        spec_buf,
        NULL
    };
    return spawn_freefall_detached(py_path, argv, false);
}
