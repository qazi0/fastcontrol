/*
 * fastcontrol: Native macOS Desktop App Shell (WKWebView + Bridge + Bonjour)
 * Reuses embedded FastControl UI (web/) and opens native full-screen Live Screen.
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <WebKit/WebKit.h>

#include "md_platform_internal.h"
#include "types.h"

#include <arpa/inet.h>
#include <cerrno>
#include <climits>
#include <dns_sd.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

static const char *kFcAppScheme = "fcapp";

/* =========================================================================
 * Helpers: Token Fingerprint, File Persistence (0600), JSON / Base64
 * ========================================================================= */

static void compute_token_fp12_str(const char *token, char out_fp[13]) {
    out_fp[0] = '\0';
    if (!token || !token[0]) return;
    unsigned char digest[32];
    unsigned int dlen = 0u;
    if (EVP_Digest(token, std::strlen(token), digest, &dlen, EVP_sha256(), NULL) != 1 || dlen < 6u) {
        return;
    }
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 6u; ++i) {
        out_fp[i * 2u] = kHex[(digest[i] >> 4u) & 0x0Fu];
        out_fp[i * 2u + 1u] = kHex[digest[i] & 0x0Fu];
    }
    out_fp[12] = '\0';
}

static bool is_tailscale_cgnat_ipv4(const char *ip) {
    if (!ip || !ip[0]) return false;
    struct in_addr v4;
    if (inet_pton(AF_INET, ip, &v4) != 1) return false;
    return (ntohl(v4.s_addr) & 0xFFC00000u) == 0x64400000u; /* 100.64.0.0/10 */
}

static NSString *normalize_origin_ns(NSString *urlStr) {
    if (urlStr.length == 0) return @"";
    NSURL *u = [NSURL URLWithString:urlStr];
    if (!u || u.scheme.length == 0 || u.host.length == 0) return @"";
    NSString *scheme = u.scheme.lowercaseString;
    NSString *host = u.host.lowercaseString;
    NSNumber *port = u.port;
    NSInteger p = port ? port.integerValue : ([scheme isEqualToString:@"https"] ? 443 : 80);
    return [NSString stringWithFormat:@"%@://%@:%ld", scheme, host, (long)p];
}

static NSString *json_encode_ns(id obj, NSString *fallback) {
    if (!obj) return fallback;
    NSError *err = nil;
    NSData *d = [NSJSONSerialization dataWithJSONObject:obj options:0 error:&err];
    if (err || !d) return fallback;
    NSString *s = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
    return s ?: fallback;
}

static id json_decode_ns(NSString *str) {
    if (str.length == 0) return nil;
    NSData *d = [str dataUsingEncoding:NSUTF8StringEncoding];
    if (!d) return nil;
    return [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
}

static NSString *read_file_string_bounded(const char *path, size_t maxBytes) {
    uint8_t *raw = NULL;
    size_t len = 0u;
    if (!read_file_bounded(path, maxBytes, &raw, &len) || !raw) {
        return nil;
    }
    NSString *s = [[NSString alloc] initWithBytes:raw length:len encoding:NSUTF8StringEncoding];
    std::free(raw);
    return s;
}

static void write_file_string_0600(const char *path, NSString *content) {
    if (!path || !content) return;
    NSData *d = [content dataUsingEncoding:NSUTF8StringEncoding];
    if (!d) return;
    (void)write_file_atomic(path, d.bytes, d.length, 0600u);
}

static void ensure_fc_dir(const char *home_dir) {
    char dir[560];
    std::snprintf(dir, sizeof(dir), "%s/.fastcontrol", home_dir);
    struct stat st;
    if (stat(dir, &st) != 0) {
        (void)mkdir(dir, 0700);
    }
}

/* =========================================================================
 * macOS First-Launch Self-Setup & Onboarding Helpers
 * ========================================================================= */

static const char *kFcLaunchAgentLabel = "com.fastcontrol";

static NSString *fc_resolve_realpath_ns(NSString *path) {
    if (path.length == 0) return @"";
    char resolved[PATH_MAX];
    if (realpath(path.UTF8String, resolved) != NULL) {
        return [NSString stringWithUTF8String:resolved];
    }
    return [path stringByStandardizingPath];
}

static bool fc_paths_match_ns(NSString *a, NSString *b) {
    if (a.length == 0 || b.length == 0) return false;
    NSString *sa = [a stringByStandardizingPath];
    NSString *sb = [b stringByStandardizingPath];
    if ([sa isEqualToString:sb]) return true;
    NSString *ra = fc_resolve_realpath_ns(sa);
    NSString *rb = fc_resolve_realpath_ns(sb);
    return ra.length > 0 && [ra isEqualToString:rb];
}

static void fc_detect_mac_app_paths(const char *home_dir,
                                    const char *bundle_path_override,
                                    const char *exec_path_override,
                                    NSString * __autoreleasing *out_bundle,
                                    NSString * __autoreleasing *out_exec,
                                    NSString * __autoreleasing *out_app_path,
                                    bool *out_in_apps,
                                    bool *out_in_ro_vol) {
    NSString *bundlePath = nil;
    if (bundle_path_override && bundle_path_override[0]) {
        bundlePath = [[NSString stringWithUTF8String:bundle_path_override] stringByStandardizingPath];
    } else {
        bundlePath = [[[NSBundle mainBundle] bundlePath] stringByStandardizingPath];
    }
    if (!bundlePath) bundlePath = @"";

    BOOL isAppBundle = [bundlePath hasSuffix:@".app"];
    NSString *execPath = nil;
    if (exec_path_override && exec_path_override[0]) {
        execPath = [[NSString stringWithUTF8String:exec_path_override] stringByStandardizingPath];
    } else if (isAppBundle) {
        execPath = [bundlePath stringByAppendingPathComponent:@"Contents/MacOS/fastcontrol"];
    } else {
        char exe_buf[PATH_MAX];
        uint32_t exe_sz = (uint32_t)sizeof(exe_buf);
        if (_NSGetExecutablePath(exe_buf, &exe_sz) == 0) {
            execPath = fc_resolve_realpath_ns([NSString stringWithUTF8String:exe_buf]);
        }
    }
    if (!execPath) execPath = @"";

    NSString *appPath = isAppBundle ? bundlePath : execPath;
    bool inRoVol = ([bundlePath hasPrefix:@"/Volumes/"] ||
                    [execPath hasPrefix:@"/Volumes/"] ||
                    [bundlePath containsString:@"/AppTranslocation/"] ||
                    [execPath containsString:@"/AppTranslocation/"]);

    bool inApps = false;
    if (isAppBundle && !inRoVol) {
        if (fc_paths_match_ns(bundlePath, @"/Applications/FastControl.app")) {
            inApps = true;
        } else if (home_dir && home_dir[0]) {
            NSString *homeNs = [[NSString stringWithUTF8String:home_dir] stringByStandardizingPath];
            NSString *userApp = [homeNs stringByAppendingPathComponent:@"Applications/FastControl.app"];
            if (fc_paths_match_ns(bundlePath, userApp)) {
                inApps = true;
            }
        }
    }

    if (out_bundle) *out_bundle = bundlePath;
    if (out_exec) *out_exec = execPath;
    if (out_app_path) *out_app_path = appPath;
    if (out_in_apps) *out_in_apps = inApps;
    if (out_in_ro_vol) *out_in_ro_vol = inRoVol;
}

static bool fc_atomic_symlink_if_needed(const char *target,
                                        const char *link_path,
                                        bool replace_existing) {
    if (!target || !target[0] || !link_path || !link_path[0]) return false;
    if (access(target, F_OK) != 0) return false;

    struct stat st;
    if (lstat(link_path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) {
            return false;
        }
        if (S_ISLNK(st.st_mode)) {
            char cur[PATH_MAX];
            ssize_t n = readlink(link_path, cur, sizeof(cur) - 1u);
            if (n > 0) {
                cur[(size_t)n] = '\0';
                if (std::strcmp(cur, target) == 0) {
                    return true;
                }
            }
            if (!replace_existing && access(link_path, F_OK) == 0) {
                return true;
            }
        } else if (!replace_existing) {
            return true;
        }
    }

    char tmp_path[PATH_MAX];
    std::snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", link_path, (int)getpid());
    (void)unlink(tmp_path);
    if (symlink(target, tmp_path) != 0) {
        return false;
    }
    if (rename(tmp_path, link_path) != 0) {
        (void)unlink(tmp_path);
        return false;
    }
    return true;
}

static bool fc_local_port_listening(int port) {
    if (port <= 0 || port > 65535) return false;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    struct sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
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
        if (poll(&pfd, 1, 50) > 0 && (pfd.revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
            int so_err = 0;
            socklen_t len = (socklen_t)sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                listening = true;
            }
        }
    }
    close(fd);
    return listening;
}

static bool fc_launchctl_is_loaded(void) {
    char target[128];
    std::snprintf(target, sizeof(target), "gui/%u/%s", (unsigned int)getuid(), kFcLaunchAgentLabel);
    char *argv[] = {
        (char *)"/bin/launchctl",
        (char *)"print",
        target,
        NULL
    };
    char out[256];
    size_t len = 0u;
    int exit_code = -1;
    MdStatus st = md_macos_run_tool_bounded_merged("/bin/launchctl",
                                                   argv,
                                                   1500u,
                                                   out,
                                                   sizeof(out),
                                                   &len,
                                                   &exit_code);
    return (st == MD_OK && exit_code == 0);
}

static bool fc_launchctl_bootstrap_plist(const char *plist_path, bool force_reload) {
    if (!plist_path || !plist_path[0] || access(plist_path, R_OK) != 0) return false;
    char domain[64];
    char target[128];
    std::snprintf(domain, sizeof(domain), "gui/%u", (unsigned int)getuid());
    std::snprintf(target, sizeof(target), "%s/%s", domain, kFcLaunchAgentLabel);

    if (force_reload && fc_launchctl_is_loaded()) {
        char *bout_argv[] = {
            (char *)"/bin/launchctl",
            (char *)"bootout",
            target,
            NULL
        };
        char out[256];
        size_t len = 0u;
        int exit_code = -1;
        (void)md_macos_run_tool_bounded_merged("/bin/launchctl",
                                               bout_argv,
                                               2000u,
                                               out,
                                               sizeof(out),
                                               &len,
                                               &exit_code);
        for (int i = 0; i < 15; ++i) {
            if (!fc_launchctl_is_loaded()) break;
            usleep(100000);
        }
    }

    char *boot_argv[] = {
        (char *)"/bin/launchctl",
        (char *)"bootstrap",
        domain,
        (char *)plist_path,
        NULL
    };
    for (int attempt = 0; attempt < 2; ++attempt) {
        char out[256];
        size_t len = 0u;
        int exit_code = -1;
        MdStatus st = md_macos_run_tool_bounded_merged("/bin/launchctl",
                                                       boot_argv,
                                                       2500u,
                                                       out,
                                                       sizeof(out),
                                                       &len,
                                                       &exit_code);
        if (st == MD_OK && exit_code == 0) {
            return true;
        }
        if (fc_launchctl_is_loaded()) {
            return true;
        }
        usleep(200000);
    }
    return fc_launchctl_is_loaded();
}

static bool fc_launchctl_kickstart_daemon(const char *plist_path) {
    char target[128];
    std::snprintf(target, sizeof(target), "gui/%u/%s", (unsigned int)getuid(), kFcLaunchAgentLabel);
    if (!fc_launchctl_is_loaded()) {
        return fc_launchctl_bootstrap_plist(plist_path, false);
    }
    char *ks_argv[] = {
        (char *)"/bin/launchctl",
        (char *)"kickstart",
        (char *)"-k",
        target,
        NULL
    };
    char out[256];
    size_t len = 0u;
    int exit_code = -1;
    MdStatus st = md_macos_run_tool_bounded_merged("/bin/launchctl",
                                                   ks_argv,
                                                   2500u,
                                                   out,
                                                   sizeof(out),
                                                   &len,
                                                   &exit_code);
    return (st == MD_OK && exit_code == 0);
}

extern "C" bool fc_macos_ensure_self_setup_fs(const char *home_dir,
                                              const char *bundle_path_override,
                                              const char *exec_path_override,
                                              FcMacSelfSetupResult *out_res) {
    @autoreleasepool {
        FcMacSelfSetupResult res;
        std::memset(&res, 0, sizeof(res));
        if (!home_dir || !home_dir[0]) {
            if (out_res) *out_res = res;
            return false;
        }

        ensure_fc_dir(home_dir);

        NSString *bundlePath = nil;
        NSString *execPath = nil;
        NSString *appPath = nil;
        bool inApps = false;
        bool inRoVol = false;
        fc_detect_mac_app_paths(home_dir,
                                bundle_path_override,
                                exec_path_override,
                                &bundlePath,
                                &execPath,
                                &appPath,
                                &inApps,
                                &inRoVol);

        res.in_applications = inApps;
        res.in_read_only_volume = inRoVol;
        std::snprintf(res.app_path, sizeof(res.app_path), "%s", appPath.UTF8String);

        char cli_link[PATH_MAX];
        std::snprintf(cli_link, sizeof(cli_link), "%s/.fastcontrol/fastcontrol", home_dir);

        char plist_path[PATH_MAX];
        std::snprintf(plist_path, sizeof(plist_path),
                      "%s/Library/LaunchAgents/%s.plist", home_dir, kFcLaunchAgentLabel);
        std::snprintf(res.plist_path, sizeof(res.plist_path), "%s", plist_path);

        if (inRoVol) {
            res.cli_symlink_ready = (access(cli_link, X_OK) == 0);
            res.plist_ready = false;
            if (out_res) *out_res = res;
            return true;
        }

        const char *exec_c = execPath.UTF8String;
        if (exec_c && exec_c[0] && access(exec_c, X_OK) == 0) {
            (void)fc_atomic_symlink_if_needed(exec_c, cli_link, inApps);

            if ([bundlePath hasSuffix:@".app"]) {
                NSString *parakeetSrc =
                    [bundlePath stringByAppendingPathComponent:@"Contents/MacOS/parakeet-ane"];
                char parakeet_link[PATH_MAX];
                std::snprintf(parakeet_link, sizeof(parakeet_link),
                              "%s/.fastcontrol/parakeet-ane", home_dir);
                if (access(parakeetSrc.UTF8String, X_OK) == 0) {
                    (void)fc_atomic_symlink_if_needed(parakeetSrc.UTF8String, parakeet_link, inApps);
                }

                NSString *freefallSrc =
                    [bundlePath stringByAppendingPathComponent:@"Contents/Resources/freefall_bridge.py"];
                char freefall_link[PATH_MAX];
                std::snprintf(freefall_link, sizeof(freefall_link),
                              "%s/.fastcontrol/freefall_bridge.py", home_dir);
                if (access(freefallSrc.UTF8String, F_OK) == 0) {
                    (void)fc_atomic_symlink_if_needed(freefallSrc.UTF8String, freefall_link, inApps);
                }
            }

            char lib_dir[PATH_MAX];
            char la_dir[PATH_MAX];
            std::snprintf(lib_dir, sizeof(lib_dir), "%s/Library", home_dir);
            std::snprintf(la_dir, sizeof(la_dir), "%s/Library/LaunchAgents", home_dir);
            struct stat dst;
            if (stat(lib_dir, &dst) != 0) (void)mkdir(lib_dir, 0755);
            if (stat(la_dir, &dst) != 0) (void)mkdir(la_dir, 0755);

            bool validExistingPlist = false;
            struct stat pst;
            if (lstat(plist_path, &pst) == 0 && S_ISREG(pst.st_mode)) {
                uint8_t *raw = NULL;
                size_t raw_len = 0u;
                if (read_file_bounded(plist_path, 65536u, &raw, &raw_len) && raw) {
                    NSData *pdata = [NSData dataWithBytes:raw length:raw_len];
                    std::free(raw);
                    id plistObj = [NSPropertyListSerialization propertyListWithData:pdata
                                                                            options:NSPropertyListImmutable
                                                                             format:NULL
                                                                              error:nil];
                    if ([plistObj isKindOfClass:[NSDictionary class]]) {
                        NSDictionary *dict = (NSDictionary *)plistObj;
                        id pa = dict[@"ProgramArguments"];
                        if ([pa isKindOfClass:[NSArray class]] && [(NSArray *)pa count] > 0) {
                            id p0 = [(NSArray *)pa objectAtIndex:0];
                            if ([p0 isKindOfClass:[NSString class]] && [(NSString *)p0 length] > 0) {
                                if (access([(NSString *)p0 UTF8String], X_OK) == 0) {
                                    validExistingPlist = true;
                                }
                            }
                        }
                    }
                }
            } else if (lstat(plist_path, &pst) == 0 && S_ISLNK(pst.st_mode)) {
                /* Never overwrite a symlinked LaunchAgent plist. */
                validExistingPlist = true;
            }

            if (validExistingPlist) {
                res.plist_ready = true;
            } else {
                NSString *logPath = [NSString stringWithFormat:@"%s/.fastcontrol/relay.log", home_dir];
                NSDictionary *plistDict = @{
                    @"Label" : [NSString stringWithUTF8String:kFcLaunchAgentLabel],
                    @"ProcessType" : @"Interactive",
                    @"ProgramArguments" : @[
                        execPath,
                        @"-no-qr",
                        @"-bind",
                        @"auto",
                        @"-tls"
                    ],
                    @"RunAtLoad" : @YES,
                    @"KeepAlive" : @YES,
                    @"StandardOutPath" : logPath,
                    @"StandardErrorPath" : logPath
                };
                NSData *xmlData =
                    [NSPropertyListSerialization dataWithPropertyList:plistDict
                                                               format:NSPropertyListXMLFormat_v1_0
                                                              options:0
                                                                error:nil];
                if (xmlData.length > 0 &&
                    write_file_atomic(plist_path, xmlData.bytes, xmlData.length, 0644u)) {
                    res.plist_written = true;
                    res.plist_ready = true;
                }
            }
        }

        res.cli_symlink_ready = (access(cli_link, X_OK) == 0);
        if (out_res) *out_res = res;
        return true;
    }
}

static NSDictionary *fc_build_onboarding_state_dict(const char *home_dir,
                                                    bool daemon_running,
                                                    bool daemon_has_perms,
                                                    bool daemon_screen_recording,
                                                    bool daemon_accessibility,
                                                    bool screen_rec_requested,
                                                    NSString *pair_link,
                                                    NSString *pair_code,
                                                    NSString *pair_code_formatted,
                                                    int pair_code_expires_in,
                                                    const char *bundle_path_override,
                                                    const char *exec_path_override) {
    NSString *bundlePath = nil;
    NSString *execPath = nil;
    NSString *appPath = nil;
    bool inApps = false;
    bool inRoVol = false;
    fc_detect_mac_app_paths(home_dir,
                            bundle_path_override,
                            exec_path_override,
                            &bundlePath,
                            &execPath,
                            &appPath,
                            &inApps,
                            &inRoVol);

    bool cliReady = false;
    if (home_dir && home_dir[0]) {
        char cli_link[PATH_MAX];
        std::snprintf(cli_link, sizeof(cli_link), "%s/.fastcontrol/fastcontrol", home_dir);
        cliReady = (access(cli_link, X_OK) == 0);
    }

    bool appScreenRec = CGPreflightScreenCaptureAccess() ? true : false;
    bool appAx = AXIsProcessTrusted() ? true : false;
    bool effScreenRec = daemon_has_perms ? (appScreenRec || daemon_screen_recording) : appScreenRec;
    bool effAx = daemon_has_perms ? (appAx || daemon_accessibility) : appAx;
    bool needsRestartForScreen =
        (daemon_running && daemon_has_perms && !daemon_screen_recording &&
         (appScreenRec || screen_rec_requested));

    int clampedExpires = pair_code_expires_in > 0 ? pair_code_expires_in : 0;
    NSString *effectiveCode = (clampedExpires > 0 && pair_code.length > 0) ? pair_code : @"";
    NSString *effectiveFmt =
        (clampedExpires > 0 && pair_code_formatted.length > 0) ? pair_code_formatted : @"";

    return @{
        @"inApplications" : @(inApps),
        @"inReadOnlyVolume" : @(inRoVol),
        @"appPath" : appPath ?: @"",
        @"daemonRunning" : @(daemon_running),
        @"screenRecording" : @(effScreenRec),
        @"accessibility" : @(effAx),
        @"needsRestartForScreen" : @(needsRestartForScreen),
        @"cliSymlinkReady" : @(cliReady),
        @"pairLink" : pair_link ?: @"",
        @"pairCode" : effectiveCode,
        @"pairCodeFormatted" : effectiveFmt,
        @"pairCodeExpiresIn" : @(clampedExpires)
    };
}

extern "C" bool fc_macos_build_onboarding_state_json(const char *home_dir,
                                                     bool daemon_running,
                                                     bool daemon_has_perms,
                                                     bool daemon_screen_recording,
                                                     bool daemon_accessibility,
                                                     bool screen_rec_requested,
                                                     const char *pair_link,
                                                     const char *pair_code,
                                                     const char *pair_code_formatted,
                                                     int pair_code_expires_in,
                                                     const char *bundle_path_override,
                                                     const char *exec_path_override,
                                                     char *out_json,
                                                     size_t out_cap) {
    @autoreleasepool {
        if (!out_json || out_cap < 3u) return false;
        NSDictionary *dict = fc_build_onboarding_state_dict(
            home_dir,
            daemon_running,
            daemon_has_perms,
            daemon_screen_recording,
            daemon_accessibility,
            screen_rec_requested,
            pair_link ? [NSString stringWithUTF8String:pair_link] : @"",
            pair_code ? [NSString stringWithUTF8String:pair_code] : @"",
            pair_code_formatted ? [NSString stringWithUTF8String:pair_code_formatted] : @"",
            pair_code_expires_in,
            bundle_path_override,
            exec_path_override);
        NSString *json = json_encode_ns(dict, nil);
        if (!json) return false;
        const char *utf8 = json.UTF8String;
        if (!utf8) return false;
        size_t len = std::strlen(utf8);
        if (len + 1u > out_cap) return false;
        std::memcpy(out_json, utf8, len + 1u);
        return true;
    }
}

/* =========================================================================
 * WKURLSchemeHandler Serving Embedded web/ Assets From webfs_lookup
 * ========================================================================= */

@interface FcWebSchemeHandler : NSObject <WKURLSchemeHandler>
@end

@implementation FcWebSchemeHandler

- (void)webView:(WKWebView *)webView startURLSchemeTask:(id<WKURLSchemeTask>)urlSchemeTask {
    (void)webView;
    NSURL *url = urlSchemeTask.request.URL;
    NSString *path = url.path;
    if (!path || path.length == 0 || [path isEqualToString:@"/"]) {
        path = @"/index.html";
    }
    const uint8_t *bytes = NULL;
    size_t len = 0u;
    const char *mime = NULL;
    if (!webfs_lookup(path.UTF8String, &bytes, &len, &mime) || !bytes) {
        NSError *notFound = [NSError errorWithDomain:NSURLErrorDomain
                                                code:NSURLErrorFileDoesNotExist
                                            userInfo:nil];
        [urlSchemeTask didFailWithError:notFound];
        return;
    }
    NSString *mimeStr = mime ? [NSString stringWithUTF8String:mime] : @"application/octet-stream";
    NSDictionary *headers = @{
        @"Content-Type" : mimeStr,
        @"Content-Length" : [NSString stringWithFormat:@"%zu", len],
        @"Cache-Control" : @"no-store",
        @"Access-Control-Allow-Origin" : @"*"
    };
    NSHTTPURLResponse *resp = [[NSHTTPURLResponse alloc] initWithURL:url
                                                          statusCode:200
                                                         HTTPVersion:@"HTTP/1.1"
                                                        headerFields:headers];
    [urlSchemeTask didReceiveResponse:resp];
    [urlSchemeTask didReceiveData:[NSData dataWithBytes:bytes length:len]];
    [urlSchemeTask didFinish];
}

- (void)webView:(WKWebView *)webView stopURLSchemeTask:(id<WKURLSchemeTask>)urlSchemeTask {
    (void)webView;
    (void)urlSchemeTask;
}

@end

/* =========================================================================
 * Bonjour (_fastcontrol._tcp.) Event-Driven Browser Using <dns_sd.h>
 * ========================================================================= */

@class FcMacAppController;

struct FcBonjourCtx;

struct FcDiscoveredRelay {
    std::string service_name;
    std::string regtype;
    std::string domain;
    uint32_t iface_index;
    std::string host_target;
    uint16_t port;
    std::string ip_v4;
    std::string ts_ip;
    std::string fp12;
    std::string txt_host;
    std::string platform;
    bool use_tls;
    bool has_screen;
    bool has_voice;
    uint16_t udp_port;
    DNSServiceRef resolve_ref;
    DNSServiceRef addr_ref;
    FcBonjourCtx *resolve_ctx;
    FcBonjourCtx *addr_ctx;
};

@interface FcNativeWsEntry : NSObject {
@public
    NSString *socketId;
    NSURLSessionWebSocketTask *task;
    dispatch_source_t openTimeoutTimer;
    dispatch_source_t pingTimer;
    dispatch_source_t pongTimeoutTimer;
    BOOL opened;
    BOOL pingInFlight;
    std::atomic<bool> closed;
}
- (void)cancelTimers;
@end

@implementation FcNativeWsEntry
- (instancetype)init {
    self = [super init];
    if (self) {
        closed.store(false, std::memory_order_relaxed);
    }
    return self;
}
- (void)cancelTimers {
    if (openTimeoutTimer) {
        dispatch_source_cancel(openTimeoutTimer);
        openTimeoutTimer = nil;
    }
    if (pingTimer) {
        dispatch_source_cancel(pingTimer);
        pingTimer = nil;
    }
    if (pongTimeoutTimer) {
        dispatch_source_cancel(pongTimeoutTimer);
        pongTimeoutTimer = nil;
    }
}
- (void)dealloc {
    [self cancelTimers];
}
@end

@interface FcMacAppController : NSObject <NSApplicationDelegate,
                                          NSWindowDelegate,
                                          WKScriptMessageHandler,
                                          WKNavigationDelegate,
                                          WKUIDelegate,
                                          NSURLSessionDelegate,
                                          NSURLSessionWebSocketDelegate> {
    Hub *_hub;
    ScreenHost *_screenHost;
    RelayConfig _cfg;
    char _serversPath[600];
    char _prefsPath[600];
    char _notifyPrefsPath[600];
    char _dataDir[560];

    NSWindow *_mainWindow;
    WKWebView *_webView;
    BOOL _webLoaded;

    NSMutableArray<NSDictionary *> *_servers;
    NSMutableDictionary *_screenPrefs;
    NSMutableDictionary *_notifyPrefs;
    NSDictionary *_pendingIntent;
    NSDictionary *_screenState;

    /* SPKI pin lookup protected by _pinMu (accessed on NSURLSession delegate queue). */
    pthread_mutex_t _pinMu;
    NSMutableDictionary<NSString *, NSString *> *_pinsByOrigin;
    NSString *_stagedOrigin;
    NSString *_stagedPin;

    NSURLSession *_netSession;
    NSURLSession *_wsSession;
    NSURLSession *_onboardingSession;
    NSMutableDictionary<NSString *, FcNativeWsEntry *> *_wsTasks;

    /* First-launch self-setup & onboarding state (main-thread cached, probed on serial queue). */
    dispatch_queue_t _onboardingQueue;
    std::atomic<bool> _onboardingRefreshInFlight;
    BOOL _onboardingDismissed;
    BOOL _screenRecordingRequested;
    BOOL _cachedDaemonRunning;
    BOOL _cachedHasDaemonPerms;
    BOOL _cachedDaemonScreenRec;
    BOOL _cachedDaemonAccessibility;
    NSString *_cachedLivePairLink;
    NSString *_cachedPairCode;
    NSString *_cachedPairCodeFormatted;
    uint64_t _cachedPairCodeExpiresAtMs;

    /* Bonjour discovery on serial GCD queue (0.0% idle CPU). */
    dispatch_queue_t _bonjourQueue;
    DNSServiceRef _browseRef;
    std::map<std::string, FcDiscoveredRelay *> _discovered;
    id _viewerEndpointObserver;
    id _viewerAudioPrefObserver;
}
- (instancetype)initWithHub:(Hub *)hub screenHost:(ScreenHost *)sh config:(const RelayConfig *)cfg;
- (void)bonjourServiceChanged:(BOOL)added
                         name:(const char *)name
                      regtype:(const char *)regtype
                       domain:(const char *)domain
                   ifaceIndex:(uint32_t)ifaceIndex;
- (void)bonjourResolvedKey:(const std::string &)key
                ifaceIndex:(uint32_t)ifaceIndex
                hostTarget:(const char *)hostTarget
                      port:(uint16_t)port
                    txtLen:(uint16_t)txtLen
                 txtRecord:(const unsigned char *)txtRecord;
- (void)bonjourSetAddressForKey:(const std::string &)key ip:(const char *)ip;
- (void)bonjourNotifyUpdated;
@end

static void parse_txt_record(const unsigned char *txt,
                             uint16_t txt_len,
                             FcDiscoveredRelay *item) {
    if (!txt || txt_len == 0u || !item) return;
    auto readKey = [&](const char *key) -> std::string {
        uint8_t vlen = 0u;
        const void *val = TXTRecordGetValuePtr(txt_len, txt, key, &vlen);
        if (!val || vlen == 0u) return std::string();
        return std::string((const char *)val, (size_t)vlen);
    };
    item->fp12 = readKey("fp");
    item->txt_host = readKey("host");
    item->ts_ip = readKey("ts");
    std::string plat = readKey("platform");
    if (plat.empty()) plat = readKey("plat");
    item->platform = plat;
    std::string tls = readKey("tls");
    item->use_tls = (tls == "1" || tls == "true");
    std::string scr = readKey("screen");
    item->has_screen = (scr == "1" || scr == "true");
    std::string vc = readKey("voice");
    item->has_voice = (vc == "1" || vc == "true");
    std::string up = readKey("udp_port");
    if (up.empty()) up = readKey("udp");
    if (!up.empty()) {
        long p = std::strtol(up.c_str(), NULL, 10);
        if (p > 0 && p <= 65535) item->udp_port = (uint16_t)p;
    }
}

struct FcBonjourCtx {
    __unsafe_unretained FcMacAppController *ctrl;
    std::string key;
};

static void DNSSD_API bonjour_addr_cb(DNSServiceRef sdRef,
                                      DNSServiceFlags flags,
                                      uint32_t ifaceIndex,
                                      DNSServiceErrorType err,
                                      const char *hostname,
                                      const struct sockaddr *address,
                                      uint32_t ttl,
                                      void *context) {
    (void)sdRef; (void)flags; (void)ifaceIndex; (void)hostname; (void)ttl;
    FcBonjourCtx *bctx = (FcBonjourCtx *)context;
    if (!bctx || err != kDNSServiceErr_NoError || !address || address->sa_family != AF_INET) {
        return;
    }
    const struct sockaddr_in *sin = (const struct sockaddr_in *)address;
    char ip[64];
    if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) return;
    /* Ignore link-local 169.254.x.x if a routable IPv4 exists. */
    if (std::strncmp(ip, "169.254.", 8u) == 0) return;
    FcMacAppController *ctrl = bctx->ctrl;
    std::string keyCopy = bctx->key;
    [ctrl bonjourSetAddressForKey:keyCopy ip:ip];
}

static void DNSSD_API bonjour_resolve_cb(DNSServiceRef sdRef,
                                         DNSServiceFlags flags,
                                         uint32_t ifaceIndex,
                                         DNSServiceErrorType err,
                                         const char *fullname,
                                         const char *hosttarget,
                                         uint16_t port_be,
                                         uint16_t txtLen,
                                         const unsigned char *txtRecord,
                                         void *context) {
    (void)sdRef; (void)flags; (void)fullname;
    FcBonjourCtx *bctx = (FcBonjourCtx *)context;
    if (!bctx || err != kDNSServiceErr_NoError) return;
    uint16_t port = ntohs(port_be);
    FcMacAppController *ctrl = bctx->ctrl;
    std::string keyCopy = bctx->key;
    [ctrl bonjourResolvedKey:keyCopy
                  ifaceIndex:ifaceIndex
                  hostTarget:(hosttarget ? hosttarget : "")
                        port:port
                      txtLen:txtLen
                   txtRecord:txtRecord];
}

static void DNSSD_API bonjour_browse_cb(DNSServiceRef sdRef,
                                        DNSServiceFlags flags,
                                        uint32_t ifaceIndex,
                                        DNSServiceErrorType err,
                                        const char *serviceName,
                                        const char *regtype,
                                        const char *replyDomain,
                                        void *context) {
    (void)sdRef;
    FcMacAppController *ctrl = (__bridge FcMacAppController *)context;
    if (!ctrl || err != kDNSServiceErr_NoError || !serviceName || !regtype || !replyDomain) return;
    bool added = (flags & kDNSServiceFlagsAdd) != 0u;
    [ctrl bonjourServiceChanged:added
                           name:serviceName
                        regtype:regtype
                         domain:replyDomain
                     ifaceIndex:ifaceIndex];
}

/* =========================================================================
 * Injected JS Bridge (window.CodexAndroid + SPKI-Pinned window.fetch Shim)
 * ========================================================================= */

static NSString *build_bridge_user_script(NSString *initJson) {
    NSData *d = [initJson dataUsingEncoding:NSUTF8StringEncoding];
    NSString *b64 = [d base64EncodedStringWithOptions:0];
    return [NSString stringWithFormat:
@"(function(){\n"
"  if (window.__fcMacBridgeInstalled) return;\n"
"  window.__fcMacBridgeInstalled = true;\n"
"  function b64ToStr(b64) {\n"
"    const bin = atob(b64);\n"
"    const bytes = new Uint8Array(bin.length);\n"
"    for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);\n"
"    return new TextDecoder('utf-8').decode(bytes);\n"
"  }\n"
"  function bytesToB64(u8) {\n"
"    let bin = '';\n"
"    const chunk = 0x8000;\n"
"    for (let i = 0; i < u8.length; i += chunk) {\n"
"      bin += String.fromCharCode.apply(null, u8.subarray(i, i + chunk));\n"
"    }\n"
"    return btoa(bin);\n"
"  }\n"
"  const init = JSON.parse(b64ToStr('%@'));\n"
"  let serversJson = JSON.stringify(init.servers || []);\n"
"  let screenPrefsJson = JSON.stringify(init.screenPrefs || { openFullScreen: true, cursorHighlight: false, autoSyncClipboard: true, streamAudio: false, streamAudioAndroid: false });\n"
"  let notifyPrefsJson = JSON.stringify(init.notifyPrefs || { completed: true, attention: true, failed: true });\n"
"  let discoveredJson = JSON.stringify(init.discovered || []);\n"
"  let pendingIntentJson = init.pendingIntent ? JSON.stringify(init.pendingIntent) : '';\n"
"  let screenStateJson = JSON.stringify(init.screenState || { covered: false, phase: 'idle' });\n"
"  let localServerIdVal = init.localServerId || 'this-mac';\n"
"  let macOnboardingJson = JSON.stringify(init.macOnboardingState || {});\n"
"  let macOnboardingDismissed = !!init.macOnboardingDismissed;\n"
"  let notifEnabled = true;\n"
"  function post(msg) { try { window.webkit.messageHandlers.fcNative.postMessage(msg); } catch {} }\n"
"  window.CodexAndroid = {\n"
"    clientPlatform: () => 'macos',\n"
"    localServerId: () => localServerIdVal,\n"
"    screenVersion: () => 2,\n"
"    appVersion: () => init.appVersion || '1.0.0',\n"
"    getServers: () => serversJson,\n"
"    setServers: (j) => { serversJson = String(j || '[]'); post({ op: 'setServers', json: serversJson }); },\n"
"    getScreenPrefs: () => screenPrefsJson,\n"
"    setScreenPrefs: (j) => { screenPrefsJson = String(j || '{}'); post({ op: 'setScreenPrefs', json: screenPrefsJson }); },\n"
"    getScreenState: () => screenStateJson,\n"
"    getDiscoveredRelays: () => discoveredJson,\n"
"    getNotificationPrefs: () => notifyPrefsJson,\n"
"    setNotificationPrefs: (j) => { notifyPrefsJson = String(j || '{}'); post({ op: 'setNotificationPrefs', json: notifyPrefsJson }); },\n"
"    notificationsEnabled: () => notifEnabled,\n"
"    setNotifications: (on) => { notifEnabled = !!on; post({ op: 'setNotifications', on: !!on }); },\n"
"    getMacOnboardingState: () => macOnboardingJson,\n"
"    refreshMacOnboardingState: (forceNewCode) => { post({ op: 'refreshMacOnboardingState', forceNewCode: !!forceNewCode }); },\n"
"    requestScreenRecording: () => { post({ op: 'requestScreenRecording' }); },\n"
"    requestAccessibility: () => { post({ op: 'requestAccessibility' }); },\n"
"    ensureMacDaemon: () => { post({ op: 'ensureMacDaemon' }); },\n"
"    restartMacDaemon: () => { post({ op: 'restartMacDaemon' }); },\n"
"    dismissMacOnboarding: () => { macOnboardingDismissed = true; post({ op: 'dismissMacOnboarding' }); },\n"
"    isMacOnboardingDismissed: () => macOnboardingDismissed,\n"
"    consumeLaunchIntent: () => { const cur = pendingIntentJson; pendingIntentJson = ''; return cur; },\n"
"    prepareRelayPairing: (url, token, pin) => { post({ op: 'prepareRelayPairing', url: String(url||''), token: String(token||''), pin: String(pin||'') }); return true; },\n"
"    clearRelayPairing: () => { post({ op: 'clearRelayPairing' }); },\n"
"    openRelaySocket: (id, serverId, base) => { post({ op: 'openRelaySocket', id: String(id), serverId: String(serverId||''), base: String(base||'') }); },\n"
"    sendRelaySocket: (id, text) => { post({ op: 'sendRelaySocket', id: String(id), text: String(text||'') }); },\n"
"    closeRelaySocket: (id) => { post({ op: 'closeRelaySocket', id: String(id) }); },\n"
"    openScreen: (j) => { post({ op: 'openScreen', json: String(j || '{}') }); },\n"
"    copy: (text) => { post({ op: 'copy', text: String(text || '') }); },\n"
"    vibrate: () => {},\n"
"    setActiveThread: () => {},\n"
"    setRunningServers: () => {}\n"
"  };\n"
"  window.__fcSetLocalServerId = (b64) => {\n"
"    try {\n"
"      const obj = JSON.parse(b64ToStr(b64));\n"
"      if (obj && typeof obj.id === 'string' && obj.id) localServerIdVal = obj.id;\n"
"    } catch {}\n"
"  };\n"
"  let userMacOnboardingCb = null;\n"
"  function applyMacOnboardingB64(b64) {\n"
"    macOnboardingJson = b64ToStr(b64);\n"
"    try {\n"
"      const st = JSON.parse(macOnboardingJson);\n"
"      if (typeof window.onMacOnboardingState === 'function') window.onMacOnboardingState(st);\n"
"      if (typeof userMacOnboardingCb === 'function') userMacOnboardingCb(b64, st);\n"
"    } catch {}\n"
"  }\n"
"  Object.defineProperty(window, '__fcMacOnboardingState', {\n"
"    configurable: true,\n"
"    enumerable: true,\n"
"    get: () => applyMacOnboardingB64,\n"
"    set: (fn) => { userMacOnboardingCb = (typeof fn === 'function') ? fn : null; }\n"
"  });\n"
"  window.__fcUpdateDiscovered = (b64) => {\n"
"    discoveredJson = b64ToStr(b64);\n"
"    try {\n"
"      const arr = JSON.parse(discoveredJson);\n"
"      if (Array.isArray(arr) && typeof window.onRelayDiscovered === 'function') {\n"
"        for (const item of arr) { if (item.serverId) window.onRelayDiscovered(item); }\n"
"      }\n"
"      if (typeof window.onNearbyComputersChanged === 'function') window.onNearbyComputersChanged(arr);\n"
"    } catch {}\n"
"  };\n"
"  window.__fcMergeDiscoveredRelay = (b64) => {\n"
"    try {\n"
"      const item = JSON.parse(b64ToStr(b64));\n"
"      if (item && item.serverId && typeof window.onRelayDiscovered === 'function') {\n"
"        window.onRelayDiscovered(item);\n"
"      }\n"
"    } catch {}\n"
"  };\n"
"  window.__fcDeliverIntent = (b64) => {\n"
"    pendingIntentJson = b64ToStr(b64);\n"
"    if (typeof window.onAndroidIntent === 'function') window.onAndroidIntent();\n"
"  };\n"
"  window.__fcRelaySocketEvent = (b64) => {\n"
"    try {\n"
"      const ev = JSON.parse(b64ToStr(b64));\n"
"      if (typeof window.onRelaySocket === 'function') window.onRelaySocket(ev);\n"
"    } catch {}\n"
"  };\n"
"  window.__fcUpdateScreenPrefs = (b64) => {\n"
"    screenPrefsJson = b64ToStr(b64);\n"
"    try {\n"
"      const p = JSON.parse(screenPrefsJson);\n"
"      if (typeof window.onScreenPrefs === 'function') window.onScreenPrefs(p);\n"
"    } catch {}\n"
"  };\n"
"  window.__fcScreenStateEvent = (b64) => {\n"
"    screenStateJson = b64ToStr(b64);\n"
"    try {\n"
"      const st = JSON.parse(screenStateJson);\n"
"      if (typeof window.onScreenState === 'function') window.onScreenState(st);\n"
"    } catch {}\n"
"  };\n"
"  const origFetch = window.fetch.bind(window);\n"
"  const pendingFetches = new Map();\n"
"  let nextFetchId = 1;\n"
"  window.__fcFetchResolve = (b64) => {\n"
"    let res;\n"
"    try { res = JSON.parse(b64ToStr(b64)); } catch { return; }\n"
"    const slot = pendingFetches.get(res.id);\n"
"    if (!slot) return;\n"
"    pendingFetches.delete(res.id);\n"
"    if (res.error) { slot.reject(new TypeError(res.error)); return; }\n"
"    let bodyBytes = new Uint8Array(0);\n"
"    if (res.bodyBase64) {\n"
"      const bin = atob(res.bodyBase64);\n"
"      bodyBytes = new Uint8Array(bin.length);\n"
"      for (let i = 0; i < bin.length; i++) bodyBytes[i] = bin.charCodeAt(i);\n"
"    }\n"
"    const hdrs = new Headers();\n"
"    if (res.headers && typeof res.headers === 'object') {\n"
"      for (const [k, v] of Object.entries(res.headers)) {\n"
"        try { hdrs.set(k, String(v)); } catch {}\n"
"      }\n"
"    }\n"
"    const st = Number(res.status) || 200;\n"
"    const body = (st === 204 || st === 304) ? null : bodyBytes;\n"
"    slot.resolve(new Response(body, { status: st, statusText: res.statusText || '', headers: hdrs }));\n"
"  };\n"
"  window.fetch = async function(input, initArg) {\n"
"    const isReq = (typeof Request !== 'undefined' && input instanceof Request);\n"
"    const urlStr = isReq ? input.url : String(input || '');\n"
"    if (!/^https?:\\/\\//i.test(urlStr)) return origFetch(input, initArg);\n"
"    const opts = initArg || {};\n"
"    const method = (opts.method || (isReq ? input.method : 'GET') || 'GET').toUpperCase();\n"
"    const hdrObj = {};\n"
"    const srcHdrs = opts.headers || (isReq ? input.headers : null);\n"
"    if (srcHdrs) {\n"
"      new Headers(srcHdrs).forEach((v, k) => { hdrObj[k] = v; });\n"
"    }\n"
"    let bodyB64 = '';\n"
"    const rawBody = (opts.body !== undefined) ? opts.body : (isReq && method !== 'GET' && method !== 'HEAD' ? await input.clone().arrayBuffer() : null);\n"
"    if (rawBody != null) {\n"
"      if (typeof rawBody === 'string') {\n"
"        bodyB64 = bytesToB64(new TextEncoder().encode(rawBody));\n"
"      } else if (rawBody instanceof ArrayBuffer) {\n"
"        bodyB64 = bytesToB64(new Uint8Array(rawBody));\n"
"      } else if (ArrayBuffer.isView(rawBody)) {\n"
"        bodyB64 = bytesToB64(new Uint8Array(rawBody.buffer, rawBody.byteOffset, rawBody.byteLength));\n"
"      } else if (typeof Blob !== 'undefined' && rawBody instanceof Blob) {\n"
"        bodyB64 = bytesToB64(new Uint8Array(await rawBody.arrayBuffer()));\n"
"      }\n"
"    }\n"
"    const id = nextFetchId++;\n"
"    return new Promise((resolve, reject) => {\n"
"      if (opts.signal?.aborted) { reject(new DOMException('Aborted', 'AbortError')); return; }\n"
"      pendingFetches.set(id, { resolve, reject });\n"
"      if (opts.signal) {\n"
"        opts.signal.addEventListener('abort', () => {\n"
"          if (pendingFetches.delete(id)) reject(new DOMException('Aborted', 'AbortError'));\n"
"        }, { once: true });\n"
"      }\n"
"      try {\n"
"        window.webkit.messageHandlers.fcFetch.postMessage({\n"
"          id, url: urlStr, method, headers: hdrObj, bodyBase64: bodyB64, pinExchange: !!opts.fcPinExchange\n"
"        });\n"
"      } catch (e) {\n"
"        pendingFetches.delete(id);\n"
"        reject(e);\n"
"      }\n"
"    });\n"
"  };\n"
"})();\n", b64];
}

@interface FcPinExchangeDelegate : NSObject <NSURLSessionDelegate>
@property(nonatomic, copy) NSString *capturedPeerPin;
@end

@implementation FcPinExchangeDelegate
- (void)URLSession:(NSURLSession *)session
didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
 completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential * _Nullable))completionHandler {
    (void)session;
    if ([challenge.protectionSpace.authenticationMethod isEqualToString:NSURLAuthenticationMethodServerTrust]) {
        SecTrustRef trust = challenge.protectionSpace.serverTrust;
        if (trust != NULL) {
            char pin_hex[65];
            if (fc_macos_trust_spki_pin(trust, pin_hex)) {
                self.capturedPeerPin = [NSString stringWithUTF8String:pin_hex];
                completionHandler(NSURLSessionAuthChallengeUseCredential,
                                  [NSURLCredential credentialForTrust:trust]);
                return;
            }
        }
    }
    completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
}
@end

/* =========================================================================
 * FcMacAppController Implementation
 * ========================================================================= */

static void mac_app_viewer_ui_cb(void *ctx, bool covered, const char *phase, const char *err);

@implementation FcMacAppController

- (instancetype)initWithHub:(Hub *)hub screenHost:(ScreenHost *)sh config:(const RelayConfig *)cfg {
    self = [super init];
    if (self) {
        _hub = hub;
        _screenHost = sh;
        if (cfg) {
            _cfg = *cfg;
        } else {
            std::memset(&_cfg, 0, sizeof(_cfg));
            _cfg.port = DEFAULT_PORT;
            const char *h = std::getenv("HOME");
            std::snprintf(_cfg.home_dir, sizeof(_cfg.home_dir), "%s", (h && h[0]) ? h : "/tmp");
            std::snprintf(_cfg.host_name, sizeof(_cfg.host_name), "Mac");
            std::snprintf(_cfg.token_file, sizeof(_cfg.token_file), "%s/.fastcontrol/token", _cfg.home_dir);
        }
        ensure_fc_dir(_cfg.home_dir);
        std::snprintf(_dataDir, sizeof(_dataDir), "%s/.fastcontrol", _cfg.home_dir);
        std::snprintf(_serversPath, sizeof(_serversPath), "%s/mac-client-servers.json", _dataDir);
        std::snprintf(_prefsPath, sizeof(_prefsPath), "%s/mac-client-prefs.json", _dataDir);
        std::snprintf(_notifyPrefsPath, sizeof(_notifyPrefsPath), "%s/mac-client-notify.json", _dataDir);

        pthread_mutex_init(&_pinMu, NULL);
        _pinsByOrigin = [NSMutableDictionary dictionary];
        _wsTasks = [NSMutableDictionary dictionary];
        _screenState = @{ @"covered" : @NO, @"phase" : @"idle" };
        _onboardingQueue = dispatch_queue_create("com.fastcontrol.onboarding", DISPATCH_QUEUE_SERIAL);
        _onboardingRefreshInFlight.store(false, std::memory_order_relaxed);
        _bonjourQueue = dispatch_queue_create("com.fastcontrol.bonjour", DISPATCH_QUEUE_SERIAL);
        _browseRef = NULL;

        [self loadPersistedState];
        [self rebuildPinIndex];

        int localPort = _cfg.port > 0 ? _cfg.port : DEFAULT_PORT;
        _cachedDaemonRunning = (_hub != NULL) ? YES : (fc_local_port_listening(localPort) ? YES : NO);
        _cachedHasDaemonPerms = (_hub != NULL) ? YES : NO;
        _cachedDaemonScreenRec = CGPreflightScreenCaptureAccess() ? YES : NO;
        _cachedDaemonAccessibility = AXIsProcessTrusted() ? YES : NO;
        _cachedLivePairLink = @"";
        _cachedPairCode = @"";
        _cachedPairCodeFormatted = @"";
        _cachedPairCodeExpiresAtMs = 0u;

        NSURLSessionConfiguration *scfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        scfg.timeoutIntervalForRequest = 15.0;
        scfg.timeoutIntervalForResource = 60.0;
        scfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        _netSession = [NSURLSession sessionWithConfiguration:scfg delegate:self delegateQueue:nil];

        /* Dedicated session for long-lived WebSockets so idle sockets never hit the 15 s / 60 s
         * HTTP fetch timeouts; connection health is actively monitored by 25 s native pings. */
        NSURLSessionConfiguration *wscfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        wscfg.timeoutIntervalForRequest = 86400.0 * 30.0;
        wscfg.timeoutIntervalForResource = 86400.0 * 30.0;
        wscfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        _wsSession = [NSURLSession sessionWithConfiguration:wscfg delegate:self delegateQueue:nil];

        NSURLSessionConfiguration *ocfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        ocfg.timeoutIntervalForRequest = 2.0;
        ocfg.timeoutIntervalForResource = 3.0;
        ocfg.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        _onboardingSession = [NSURLSession sessionWithConfiguration:ocfg];

        __weak FcMacAppController *weakSelf = self;
        _viewerEndpointObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:@"FcViewerDiscoveredEndpointNotification"
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification *note) {
                        FcMacAppController *strong = weakSelf;
                        if (!strong) return;
                        NSDictionary *info = note.userInfo;
                        NSString *sid = [info[@"serverId"] isKindOfClass:[NSString class]] ? info[@"serverId"] : @"";
                        NSArray *urls = [info[@"urls"] isKindOfClass:[NSArray class]] ? info[@"urls"] : nil;
                        if (sid.length > 0 && urls.count > 0) {
                            [strong mergeDiscoveredUrls:urls forServerId:sid];
                        }
                    }];
        _viewerAudioPrefObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:@"FcViewerAudioPrefChangedNotification"
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification *note) {
                        FcMacAppController *strong = weakSelf;
                        if (!strong || !strong->_screenPrefs) return;
                        NSDictionary *info = note.userInfo;
                        BOOL isAndroid = [info[@"isAndroid"] boolValue];
                        BOOL enabled = [info[@"enabled"] boolValue];
                        NSString *key = isAndroid ? @"streamAudioAndroid" : @"streamAudio";
                        strong->_screenPrefs[key] = @(enabled);
                        write_file_string_0600(strong->_prefsPath,
                                               json_encode_ns(strong->_screenPrefs, @"{}"));
                        [strong evalJsWithB64Fn:@"__fcUpdateScreenPrefs"
                                     jsonObject:strong->_screenPrefs];
                    }];
    }
    return self;
}

- (void)dealloc {
    if (_viewerEndpointObserver) {
        [[NSNotificationCenter defaultCenter] removeObserver:_viewerEndpointObserver];
        _viewerEndpointObserver = nil;
    }
    if (_viewerAudioPrefObserver) {
        [[NSNotificationCenter defaultCenter] removeObserver:_viewerAudioPrefObserver];
        _viewerAudioPrefObserver = nil;
    }
    [self stopBonjour];
    [self closeAllWebSockets];
    [_onboardingSession invalidateAndCancel];
    _onboardingSession = nil;
    [_wsSession invalidateAndCancel];
    _wsSession = nil;
    [_netSession invalidateAndCancel];
    _netSession = nil;
    pthread_mutex_destroy(&_pinMu);
}

- (void)loadPersistedState {
    NSString *sraw = read_file_string_bounded(_serversPath, 262144u);
    id parsed = json_decode_ns(sraw);
    _servers = [parsed isKindOfClass:[NSArray class]]
        ? [NSMutableArray arrayWithArray:(NSArray *)parsed]
        : [NSMutableArray array];

    NSString *praw = read_file_string_bounded(_prefsPath, 16384u);
    id pp = json_decode_ns(praw);
    _screenPrefs = [pp isKindOfClass:[NSDictionary class]]
        ? [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)pp]
        : [NSMutableDictionary dictionaryWithDictionary:@{
            @"openFullScreen" : @YES,
            @"cursorHighlight" : @NO,
            @"autoSyncClipboard" : @YES,
            @"streamAudio" : @NO,
            @"streamAudioAndroid" : @NO
        }];
    if (_screenPrefs[@"openFullScreen"] == nil) {
        _screenPrefs[@"openFullScreen"] = @YES;
    }
    if (_screenPrefs[@"streamAudioAndroid"] == nil) {
        _screenPrefs[@"streamAudioAndroid"] = @NO;
    }
    _onboardingDismissed = [_screenPrefs[@"onboardingDismissed"] boolValue];

    NSString *nraw = read_file_string_bounded(_notifyPrefsPath, 16384u);
    id np = json_decode_ns(nraw);
    _notifyPrefs = [np isKindOfClass:[NSDictionary class]]
        ? [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)np]
        : [NSMutableDictionary dictionaryWithDictionary:@{
            @"completed" : @YES,
            @"attention" : @YES,
            @"failed" : @YES
        }];

    /* Auto-seed "This Mac" on first launch if local token exists and no entry already matches. */
    (void)[self ensureThisMacServerSeededAndNotify:NO];
}

- (NSString *)readLocalTokenString {
    if (_cfg.token[0] != '\0') {
        return [NSString stringWithUTF8String:_cfg.token];
    }
    NSString *tokFile = read_file_string_bounded(_cfg.token_file, 4096u);
    if (tokFile.length > 0) {
        return [tokFile stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    }
    return nil;
}

- (BOOL)ensureThisMacServerSeededAndNotify:(BOOL)notifyWebView {
    NSString *localToken = [self readLocalTokenString];
    if (localToken.length < 32) {
        return NO;
    }
    int localPort = _cfg.port > 0 ? _cfg.port : DEFAULT_PORT;
    NSString *localUrl = [NSString stringWithFormat:@"http://127.0.0.1:%d", localPort];
    NSString *hostName = (_cfg.host_name[0] != '\0')
        ? [NSString stringWithUTF8String:_cfg.host_name]
        : ([[NSHost currentHost] localizedName] ?: @"This Mac");

    NSInteger existingIdx = NSNotFound;
    for (NSUInteger i = 0; i < _servers.count; ++i) {
        NSDictionary *entry = _servers[i];
        if (![entry isKindOfClass:[NSDictionary class]]) continue;
        NSString *eplat = [entry[@"platform"] isKindOfClass:[NSString class]] ? entry[@"platform"] : @"";
        if (eplat.length > 0 && [eplat.lowercaseString isEqualToString:@"android"]) continue;
        NSString *eid = [entry[@"id"] isKindOfClass:[NSString class]] ? entry[@"id"] : @"";
        NSString *eu = [entry[@"url"] isKindOfClass:[NSString class]] ? entry[@"url"] : @"";
        NSString *et = [entry[@"token"] isKindOfClass:[NSString class]] ? entry[@"token"] : @"";
        if ([eu isEqualToString:localUrl] || [et isEqualToString:localToken] || [eid isEqualToString:@"this-mac"]) {
            existingIdx = (NSInteger)i;
            break;
        }
    }

    if (existingIdx != NSNotFound) {
        NSDictionary *cur = _servers[(NSUInteger)existingIdx];
        NSString *curTok = [cur[@"token"] isKindOfClass:[NSString class]] ? cur[@"token"] : @"";
        if (![curTok isEqualToString:localToken]) {
            NSMutableDictionary *updated = [NSMutableDictionary dictionaryWithDictionary:cur];
            updated[@"token"] = localToken;
            updated[@"url"] = localUrl;
            _servers[(NSUInteger)existingIdx] = updated;
            write_file_string_0600(_serversPath, json_encode_ns(_servers, @"[]"));
            [self rebuildPinIndex];
            if (notifyWebView) {
                NSDictionary *pairIntent = @{
                    @"type" : @"pair",
                    @"url" : localUrl,
                    @"token" : localToken,
                    @"name" : hostName,
                    @"pin" : @"",
                    @"alts" : @[],
                    @"platform" : @"darwin"
                };
                if (_webLoaded) {
                    [self evalJsWithB64Fn:@"__fcDeliverIntent" jsonObject:pairIntent];
                } else {
                    _pendingIntent = pairIntent;
                }
            }
            return YES;
        }
        return NO;
    }

    NSDictionary *selfEntry = @{
        @"id" : @"this-mac",
        @"url" : localUrl,
        @"token" : localToken,
        @"name" : hostName,
        @"custom" : @NO,
        @"pin" : @"",
        @"alts" : @[],
        @"platform" : @"darwin"
    };
    [_servers insertObject:selfEntry atIndex:0];
    write_file_string_0600(_serversPath, json_encode_ns(_servers, @"[]"));
    [self rebuildPinIndex];
    if (notifyWebView) {
        NSDictionary *pairIntent = @{
            @"type" : @"pair",
            @"url" : localUrl,
            @"token" : localToken,
            @"name" : hostName,
            @"pin" : @"",
            @"alts" : @[],
            @"platform" : @"darwin"
        };
        if (_webLoaded) {
            [self evalJsWithB64Fn:@"__fcDeliverIntent" jsonObject:pairIntent];
        } else {
            _pendingIntent = pairIntent;
        }
    }
    return YES;
}

- (void)rebuildPinIndex {
    pthread_mutex_lock(&_pinMu);
    [_pinsByOrigin removeAllObjects];
    for (NSDictionary *s in _servers) {
        NSString *pinRaw = [s[@"pin"] isKindOfClass:[NSString class]] ? s[@"pin"] : @"";
        if (pinRaw.length != 64) continue;
        NSString *pin = pinRaw.lowercaseString;
        NSString *u = [s[@"url"] isKindOfClass:[NSString class]] ? s[@"url"] : @"";
        NSString *orig = normalize_origin_ns(u);
        if (orig.length > 0) _pinsByOrigin[orig] = pin;
        NSArray *alts = [s[@"alts"] isKindOfClass:[NSArray class]] ? s[@"alts"] : nil;
        for (id a in alts) {
            if ([a isKindOfClass:[NSString class]]) {
                NSString *ao = normalize_origin_ns((NSString *)a);
                if (ao.length > 0) _pinsByOrigin[ao] = pin;
            }
        }
    }
    pthread_mutex_unlock(&_pinMu);
}

- (NSString *)expectedPinForURL:(NSURL *)url {
    if (!url || ![url.scheme.lowercaseString isEqualToString:@"https"]) return nil;
    NSString *orig = normalize_origin_ns(url.absoluteString);
    if (orig.length == 0) return nil;
    pthread_mutex_lock(&_pinMu);
    NSString *pin = _pinsByOrigin[orig];
    if (!pin && _stagedOrigin.length > 0 && [_stagedOrigin isEqualToString:orig] && _stagedPin.length == 64) {
        pin = _stagedPin;
    }
    pthread_mutex_unlock(&_pinMu);
    return pin;
}

/* =========================================================================
 * Native Menu Bar & Main Window Setup
 * ========================================================================= */

- (void)setupMainMenu {
    NSMenu *mainMenu = [[NSMenu alloc] init];

    /* FastControl Menu */
    NSMenuItem *appItem = [[NSMenuItem alloc] init];
    NSMenu *appMenu = [[NSMenu alloc] initWithTitle:@"FastControl"];
    [appMenu addItemWithTitle:@"About FastControl" action:@selector(orderFrontStandardAboutPanel:) keyEquivalent:@""];
    [appMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *settingsItem = [appMenu addItemWithTitle:@"Settings" action:@selector(onMenuSettings:) keyEquivalent:@","];
    settingsItem.target = self;
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"Hide FastControl" action:@selector(hide:) keyEquivalent:@"h"];
    NSMenuItem *hideOthers = [appMenu addItemWithTitle:@"Hide Others" action:@selector(hideOtherApplications:) keyEquivalent:@"h"];
    hideOthers.keyEquivalentModifierMask = NSEventModifierFlagOption | NSEventModifierFlagCommand;
    [appMenu addItemWithTitle:@"Show All" action:@selector(unhideAllApplications:) keyEquivalent:@""];
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"Quit FastControl" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;
    [mainMenu addItem:appItem];

    /* File Menu */
    NSMenuItem *fileItem = [[NSMenuItem alloc] init];
    NSMenu *fileMenu = [[NSMenu alloc] initWithTitle:@"File"];
    NSMenuItem *pairItem = [fileMenu addItemWithTitle:@"Pair Computer" action:@selector(onMenuSettings:) keyEquivalent:@"p"];
    pairItem.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagShift;
    pairItem.target = self;
    NSMenuItem *copyLinkItem = [fileMenu addItemWithTitle:@"Copy This Mac's Pairing Link"
                                                  action:@selector(onMenuCopyLocalPairLink:)
                                           keyEquivalent:@""];
    copyLinkItem.target = self;
    [fileMenu addItem:[NSMenuItem separatorItem]];
    [fileMenu addItemWithTitle:@"Close Window" action:@selector(performClose:) keyEquivalent:@"w"];
    fileItem.submenu = fileMenu;
    [mainMenu addItem:fileItem];

    /* Edit Menu (required for Cmd+C/V/X/A/Z in WKWebView inputs) */
    NSMenuItem *editItem = [[NSMenuItem alloc] init];
    NSMenu *editMenu = [[NSMenu alloc] initWithTitle:@"Edit"];
    [editMenu addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    [editMenu addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"Z"];
    [editMenu addItem:[NSMenuItem separatorItem]];
    [editMenu addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [editMenu addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [editMenu addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [editMenu addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    editItem.submenu = editMenu;
    [mainMenu addItem:editItem];

    /* View Menu */
    NSMenuItem *viewItem = [[NSMenuItem alloc] init];
    NSMenu *viewMenu = [[NSMenu alloc] initWithTitle:@"View"];
    NSMenuItem *reloadItem = [viewMenu addItemWithTitle:@"Reload" action:@selector(onMenuReload:) keyEquivalent:@"r"];
    reloadItem.target = self;
    [viewMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *zoomInItem = [viewMenu addItemWithTitle:@"Zoom In" action:@selector(onMenuZoomIn:) keyEquivalent:@"+"];
    zoomInItem.keyEquivalentModifierMask = NSEventModifierFlagCommand;
    zoomInItem.target = self;
    NSMenuItem *zoomOutItem = [viewMenu addItemWithTitle:@"Zoom Out" action:@selector(onMenuZoomOut:) keyEquivalent:@"-"];
    zoomOutItem.keyEquivalentModifierMask = NSEventModifierFlagCommand;
    zoomOutItem.target = self;
    NSMenuItem *zoomResetItem = [viewMenu addItemWithTitle:@"Actual Size" action:@selector(onMenuZoomReset:) keyEquivalent:@"0"];
    zoomResetItem.keyEquivalentModifierMask = NSEventModifierFlagCommand;
    zoomResetItem.target = self;
    [viewMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *fsItem = [viewMenu addItemWithTitle:@"Toggle Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"];
    fsItem.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagControl;
    viewItem.submenu = viewMenu;
    [mainMenu addItem:viewItem];

    /* Window Menu */
    NSMenuItem *winItem = [[NSMenuItem alloc] init];
    NSMenu *winMenu = [[NSMenu alloc] initWithTitle:@"Window"];
    [winMenu addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [winMenu addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
    [winMenu addItem:[NSMenuItem separatorItem]];
    [winMenu addItemWithTitle:@"Bring All To Front" action:@selector(arrangeInFront:) keyEquivalent:@""];
    winItem.submenu = winMenu;
    [mainMenu addItem:winItem];

    [NSApp setMainMenu:mainMenu];
    [NSApp setWindowsMenu:winMenu];
}

- (NSString *)detectLocalServerId {
    NSString *localToken = nil;
    if (_cfg.token[0] != '\0') {
        localToken = [NSString stringWithUTF8String:_cfg.token];
    } else {
        NSString *tokFile = read_file_string_bounded(_cfg.token_file, 4096u);
        if (tokFile.length > 0) {
            localToken = [tokFile stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        }
    }
    int localPort = _cfg.port > 0 ? _cfg.port : DEFAULT_PORT;
    for (NSDictionary *entry in _servers) {
        if (![entry isKindOfClass:[NSDictionary class]]) continue;
        NSString *eplat = [entry[@"platform"] isKindOfClass:[NSString class]] ? entry[@"platform"] : @"";
        if (eplat.length > 0 && [[eplat lowercaseString] isEqualToString:@"android"]) {
            continue;
        }
        NSString *eid = [entry[@"id"] isKindOfClass:[NSString class]] ? entry[@"id"] : @"";
        NSString *eu = [entry[@"url"] isKindOfClass:[NSString class]] ? entry[@"url"] : @"";
        NSString *et = [entry[@"token"] isKindOfClass:[NSString class]] ? entry[@"token"] : @"";
        BOOL isLocalLoopback = NO;
        if (eu.length > 0) {
            NSURLComponents *comps = [NSURLComponents componentsWithString:eu];
            NSString *host = comps.host.lowercaseString;
            NSInteger port = -1;
            if (comps.port != nil) {
                port = comps.port.integerValue;
            } else if ([comps.scheme.lowercaseString isEqualToString:@"http"]) {
                port = 80;
            } else if ([comps.scheme.lowercaseString isEqualToString:@"https"]) {
                port = 443;
            }
            if (([host isEqualToString:@"127.0.0.1"] ||
                 [host isEqualToString:@"localhost"] ||
                 [host isEqualToString:@"::1"]) &&
                port == (NSInteger)localPort) {
                isLocalLoopback = YES;
            }
        }
        if ([eid isEqualToString:@"this-mac"] ||
            (localToken.length >= 32 && [et isEqualToString:localToken]) ||
            isLocalLoopback) {
            return eid.length > 0 ? eid : @"this-mac";
        }
    }
    return @"this-mac";
}

- (WKUserScript *)makeFreshBridgeUserScript {
    NSDictionary *initPayload = @{
        @"appVersion" : [NSString stringWithUTF8String:RELAY_VERSION_STR],
        @"localServerId" : [self detectLocalServerId],
        @"servers" : _servers ?: @[],
        @"screenPrefs" : _screenPrefs ?: @{},
        @"notifyPrefs" : _notifyPrefs ?: @{},
        @"discovered" : [self buildDiscoveredArraySnapshot],
        @"pendingIntent" : _pendingIntent ?: [NSNull null],
        @"screenState" : _screenState ?: @{ @"covered" : @NO, @"phase" : @"idle" },
        @"macOnboardingState" : [self buildOnboardingStateDictionary],
        @"macOnboardingDismissed" : @(_onboardingDismissed)
    };
    _pendingIntent = nil;
    NSString *bridgeJs = build_bridge_user_script(json_encode_ns(initPayload, @"{}"));
    return [[WKUserScript alloc] initWithSource:bridgeJs
                                  injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                               forMainFrameOnly:YES];
}

- (void)buildMainWindow {
    if (_mainWindow) {
        [_mainWindow makeKeyAndOrderFront:nil];
        return;
    }

    NSScreen *scr = [NSScreen mainScreen];
    NSRect vis = scr ? scr.visibleFrame : NSMakeRect(0, 0, 1440, 900);
    CGFloat w = std::min((CGFloat)1320.0, vis.size.width * 0.90);
    CGFloat h = std::min((CGFloat)860.0, vis.size.height * 0.90);
    NSRect rect = NSMakeRect(vis.origin.x + (vis.size.width - w) * 0.5,
                             vis.origin.y + (vis.size.height - h) * 0.5,
                             w, h);

    NSWindowStyleMask mask = NSWindowStyleMaskTitled |
                             NSWindowStyleMaskClosable |
                             NSWindowStyleMaskMiniaturizable |
                             NSWindowStyleMaskResizable;
    _mainWindow = [[NSWindow alloc] initWithContentRect:rect
                                              styleMask:mask
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    _mainWindow.delegate = self;
    _mainWindow.title = @"FastControl";
    _mainWindow.minSize = NSMakeSize(390, 600);
    _mainWindow.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    [_mainWindow setFrameAutosaveName:@"FastControlMainWindow"];

    WKWebViewConfiguration *wcfg = [[WKWebViewConfiguration alloc] init];
    wcfg.websiteDataStore = [WKWebsiteDataStore defaultDataStore];
    [wcfg setURLSchemeHandler:[[FcWebSchemeHandler alloc] init]
                 forURLScheme:[NSString stringWithUTF8String:kFcAppScheme]];

    WKUserContentController *ucc = [[WKUserContentController alloc] init];
    [ucc addUserScript:[self makeFreshBridgeUserScript]];
    [ucc addScriptMessageHandler:self name:@"fcNative"];
    [ucc addScriptMessageHandler:self name:@"fcFetch"];
    wcfg.userContentController = ucc;

    _webView = [[WKWebView alloc] initWithFrame:_mainWindow.contentView.bounds configuration:wcfg];
    _webView.navigationDelegate = self;
    _webView.UIDelegate = self;
    _webView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [_mainWindow.contentView addSubview:_webView];

    NSURL *entryUrl = [NSURL URLWithString:@"fcapp://app/index.html"];
    [_webView loadRequest:[NSURLRequest requestWithURL:entryUrl]];

    [_mainWindow makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (void)evalJsWithB64Fn:(NSString *)fnName jsonObject:(id)obj {
    NSString *json = json_encode_ns(obj, @"{}");
    NSData *d = [json dataUsingEncoding:NSUTF8StringEncoding];
    NSString *b64 = [d base64EncodedStringWithOptions:0];
    NSString *call = [NSString stringWithFormat:@"window.%@ && window.%@('%@');", fnName, fnName, b64];
    if ([NSThread isMainThread]) {
        if (_webView) {
            [_webView evaluateJavaScript:call completionHandler:nil];
        }
        return;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self->_webView) {
            [self->_webView evaluateJavaScript:call completionHandler:nil];
        }
    });
}

/* =========================================================================
 * NSApplicationDelegate & Menu Actions
 * ========================================================================= */

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    FcMacSelfSetupResult setupRes;
    std::memset(&setupRes, 0, sizeof(setupRes));
    (void)fc_macos_ensure_self_setup_fs(_cfg.home_dir, NULL, NULL, &setupRes);

    [self setupMainMenu];
    [self buildMainWindow];
    [self startBonjour];

    if (!setupRes.in_read_only_volume && (_hub == NULL) &&
        (!_cachedDaemonRunning || setupRes.plist_written)) {
        [self ensureMacDaemonAsyncForceReload:setupRes.plist_written fetchPairCode:YES];
    } else {
        BOOL needCode = (!_onboardingDismissed &&
                         (!_cachedDaemonRunning ||
                          !CGPreflightScreenCaptureAccess() ||
                          !AXIsProcessTrusted()));
        [self refreshMacOnboardingStateAsyncFetchPairCode:needCode forceNewCode:NO];
    }
}

- (BOOL)applicationShouldHandleReopen:(NSApplication *)sender hasVisibleWindows:(BOOL)flag {
    (void)sender;
    if (!flag) {
        [self buildMainWindow];
    } else if (_mainWindow) {
        [_mainWindow makeKeyAndOrderFront:nil];
    }
    return YES;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    (void)sender;
    /* Quit cleanly when user closes the main window and no remote viewer is open. */
    return !fc_mac_viewer_is_window_open();
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    fc_mac_viewer_close_window();
    [self stopBonjour];
    [self closeAllWebSockets];
    [_onboardingSession invalidateAndCancel];
    [_wsSession invalidateAndCancel];
    _wsSession = nil;
    [_netSession invalidateAndCancel];
    _netSession = nil;
    if (_webView) {
        _webView.navigationDelegate = nil;
        _webView.UIDelegate = nil;
        [_webView.configuration.userContentController removeScriptMessageHandlerForName:@"fcNative"];
        [_webView.configuration.userContentController removeScriptMessageHandlerForName:@"fcFetch"];
    }
}

- (void)application:(NSApplication *)application openURLs:(NSArray<NSURL *> *)urls {
    (void)application;
    for (NSURL *url in urls) {
        if (![url.scheme.lowercaseString isEqualToString:@"fastcontrol"]) continue;
        if (![url.host.lowercaseString isEqualToString:@"pair"]) continue;
        NSURLComponents *comps = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
        NSString *pUrl = nil, *pTok = nil, *pName = nil, *pPin = nil, *pAlts = nil, *pPlat = nil;
        for (NSURLQueryItem *q in comps.queryItems) {
            NSString *val = [q.value stringByReplacingOccurrencesOfString:@"+" withString:@" "];
            if ([q.name isEqualToString:@"url"]) pUrl = q.value;
            else if ([q.name isEqualToString:@"t"]) pTok = q.value;
            else if ([q.name isEqualToString:@"name"]) pName = val;
            else if ([q.name isEqualToString:@"pin"]) pPin = q.value;
            else if ([q.name isEqualToString:@"alts"]) pAlts = q.value;
            else if ([q.name isEqualToString:@"platform"]) pPlat = q.value;
        }
        if (pUrl.length == 0 || pTok.length == 0) continue;
        NSArray *altsArr = @[];
        if (pAlts.length > 0) {
            id parsed = json_decode_ns(pAlts);
            if ([parsed isKindOfClass:[NSArray class]]) altsArr = (NSArray *)parsed;
        }
        NSMutableDictionary *intent = [NSMutableDictionary dictionaryWithDictionary:@{
            @"type" : @"pair",
            @"url" : pUrl,
            @"token" : pTok,
            @"name" : pName ?: @"",
            @"pin" : pPin ?: @"",
            @"alts" : altsArr
        }];
        if (pPlat.length > 0) {
            intent[@"platform"] = pPlat.lowercaseString;
        }
        if (_webLoaded) {
            [self evalJsWithB64Fn:@"__fcDeliverIntent" jsonObject:intent];
        } else {
            _pendingIntent = intent;
        }
        [self buildMainWindow];
    }
}

- (void)onMenuSettings:(id)sender {
    (void)sender;
    if (_webView) {
        [_webView evaluateJavaScript:@"if (typeof openSheet === 'function') openSheet('macs');"
                   completionHandler:nil];
    }
}

- (void)onMenuReload:(id)sender {
    (void)sender;
    [self closeAllWebSockets];
    [self loadPersistedState];
    [self rebuildPinIndex];
    if (_webView) {
        WKUserContentController *ucc = _webView.configuration.userContentController;
        [ucc removeAllUserScripts];
        [ucc addUserScript:[self makeFreshBridgeUserScript]];
        [_webView reload];
    }
}

- (void)onMenuZoomIn:(id)sender {
    (void)sender;
    if (_webView) {
        [_webView evaluateJavaScript:@"if (typeof window.fcAdjustZoom === 'function') window.fcAdjustZoom(0.1);"
                   completionHandler:nil];
    }
}

- (void)onMenuZoomOut:(id)sender {
    (void)sender;
    if (_webView) {
        [_webView evaluateJavaScript:@"if (typeof window.fcAdjustZoom === 'function') window.fcAdjustZoom(-0.1);"
                   completionHandler:nil];
    }
}

- (void)onMenuZoomReset:(id)sender {
    (void)sender;
    if (_webView) {
        [_webView evaluateJavaScript:@"if (typeof window.fcResetZoom === 'function') window.fcResetZoom();"
                   completionHandler:nil];
    }
}

- (NSString *)buildLocalPairLinkFallback {
    char link[4096];
    link[0] = '\0';
    if (_hub) {
        char urls[16][256];
        char pin[65];
        pin[0] = '\0';
        size_t n = hub_get_addresses(_hub, urls, 16, pin, sizeof(pin));
        const char *ptrs[16];
        for (size_t i = 0u; i < n; ++i) ptrs[i] = urls[i];
        const RelayConfig *hcfg = hub_config(_hub);
        if (hcfg && n > 0u) {
            (void)pairing_build_link(hcfg->host_name, ptrs, n, hcfg->token, pin, link, sizeof(link));
        }
    } else {
        /* Build pairing link from local ~/.fastcontrol/token + discovered LAN/Tailscale IPs. */
        NSString *tok = [self readLocalTokenString];
        if (tok.length >= 32) {
            char ips[16][64];
            char pref[64];
            size_t cnt = net_discover_addrs(ips, 16u, pref, sizeof(pref));
            char urls[16][256];
            const char *ptrs[16];
            size_t ucnt = 0u;
            char cert_path[600];
            char pin[65] = "";
            std::snprintf(cert_path, sizeof(cert_path), "%s/tls/cert.pem", _dataDir);
            bool has_tls = fc_macos_pem_file_spki_pin(cert_path, pin);
            const char *scheme = has_tls ? "https" : "http";
            int port = _cfg.port > 0 ? _cfg.port : DEFAULT_PORT;
            for (size_t i = 0u; i < cnt && ucnt < 16u; ++i) {
                if (std::strncmp(ips[i], "127.", 4u) == 0 || std::strcmp(ips[i], "::1") == 0) continue;
                std::snprintf(urls[ucnt], sizeof(urls[0]), "%s://%s:%d", scheme, ips[i], port);
                ptrs[ucnt] = urls[ucnt];
                ucnt++;
            }
            if (ucnt > 0u) {
                (void)pairing_build_link(_cfg.host_name, ptrs, ucnt, tok.UTF8String,
                                         has_tls ? pin : "", link, sizeof(link));
            }
        }
    }
    return link[0] != '\0' ? [NSString stringWithUTF8String:link] : @"";
}

- (NSDictionary *)buildOnboardingStateDictionary {
    int expiresIn = 0;
    if (_cachedPairCode.length == 6 && _cachedPairCodeExpiresAtMs > 0u) {
        uint64_t nowMs = monotonic_ms();
        if (_cachedPairCodeExpiresAtMs > nowMs) {
            expiresIn = (int)((_cachedPairCodeExpiresAtMs - nowMs + 500u) / 1000u);
        }
    }
    NSString *link = (_cachedLivePairLink.length > 0)
        ? _cachedLivePairLink
        : [self buildLocalPairLinkFallback];
    return fc_build_onboarding_state_dict(_cfg.home_dir,
                                          _cachedDaemonRunning ? true : false,
                                          _cachedHasDaemonPerms ? true : false,
                                          _cachedDaemonScreenRec ? true : false,
                                          _cachedDaemonAccessibility ? true : false,
                                          _screenRecordingRequested ? true : false,
                                          link,
                                          _cachedPairCode,
                                          _cachedPairCodeFormatted,
                                          expiresIn,
                                          NULL,
                                          NULL);
}

- (void)pushMacOnboardingStateToWebView {
    if (![NSThread isMainThread]) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self pushMacOnboardingStateToWebView];
        });
        return;
    }
    NSDictionary *st = [self buildOnboardingStateDictionary];
    if (_webLoaded) {
        [self evalJsWithB64Fn:@"__fcMacOnboardingState" jsonObject:st];
    }
}

- (NSDictionary *)syncLocalHttpJsonPath:(NSString *)path
                                 method:(NSString *)method
                                  token:(NSString *)token
                             statusCode:(NSInteger *)outStatus {
    if (outStatus) *outStatus = 0;
    NSURLSession *sess = _onboardingSession;
    if (!sess || path.length == 0) return nil;
    int port = _cfg.port > 0 ? _cfg.port : DEFAULT_PORT;
    NSURL *url = [NSURL URLWithString:[NSString stringWithFormat:@"http://127.0.0.1:%d%@", port, path]];
    if (!url) return nil;
    NSMutableURLRequest *req =
        [NSMutableURLRequest requestWithURL:url
                                cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                            timeoutInterval:2.0];
    req.HTTPMethod = method ?: @"GET";
    if (token.length > 0) {
        [req setValue:[NSString stringWithFormat:@"Bearer %@", token] forHTTPHeaderField:@"Authorization"];
    }
    __block NSData *respData = nil;
    __block NSInteger status = 0;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    NSURLSessionDataTask *task =
        [sess dataTaskWithRequest:req
                completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
                    if (!error && [response isKindOfClass:[NSHTTPURLResponse class]]) {
                        status = ((NSHTTPURLResponse *)response).statusCode;
                        respData = data;
                    }
                    dispatch_semaphore_signal(sem);
                }];
    [task resume];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2500 * NSEC_PER_MSEC))) != 0) {
        [task cancel];
        return nil;
    }
    if (outStatus) *outStatus = status;
    if (status != 200 || respData.length == 0) return nil;
    id parsed = [NSJSONSerialization JSONObjectWithData:respData options:0 error:nil];
    return [parsed isKindOfClass:[NSDictionary class]] ? (NSDictionary *)parsed : nil;
}

- (void)probeDaemonAndPublishOnOnboardingQueueFetchPairCode:(BOOL)fetchPairCode
                                          cachedCodeValid:(BOOL)cachedCodeValid {
    BOOL daemonRunning = NO;
    BOOL hasDaemonPerms = NO;
    BOOL daemonScreenRec = NO;
    BOOL daemonAx = NO;
    NSString *livePairLink = nil;
    NSString *newCode = nil;
    NSString *newFormatted = nil;
    uint64_t newExpiresAtMs = 0u;
    BOOL clearPairCode = NO;

    if (_hub != NULL) {
        daemonRunning = YES;
        hasDaemonPerms = YES;
        daemonScreenRec = CGPreflightScreenCaptureAccess() ? YES : NO;
        daemonAx = AXIsProcessTrusted() ? YES : NO;
        livePairLink = [self buildLocalPairLinkFallback];
        if (fetchPairCode && !cachedCodeValid) {
            char code[7];
            uint32_t ttlSec = 0u;
            if (hub_generate_pair_code(_hub, code, &ttlSec)) {
                char fmt[16];
                std::snprintf(fmt, sizeof(fmt), "%.3s %.3s", code, code + 3);
                newCode = [NSString stringWithUTF8String:code];
                newFormatted = [NSString stringWithUTF8String:fmt];
                newExpiresAtMs = monotonic_ms() + (uint64_t)ttlSec * 1000u;
            }
        }
    } else {
        NSString *token = [self readLocalTokenString];
        NSInteger cpStatus = 0;
        NSDictionary *cp = nil;
        if (token.length >= 32) {
            cp = [self syncLocalHttpJsonPath:@"/api/control-panel"
                                      method:@"GET"
                                       token:token
                                  statusCode:&cpStatus];
        }
        if (cpStatus == 200 && cp != nil) {
            daemonRunning = YES;
            NSDictionary *scr = [cp[@"screen"] isKindOfClass:[NSDictionary class]] ? cp[@"screen"] : nil;
            NSDictionary *perms = [scr[@"permissions"] isKindOfClass:[NSDictionary class]] ? scr[@"permissions"] : nil;
            if (perms != nil) {
                hasDaemonPerms = YES;
                daemonScreenRec = [perms[@"screenRecording"] boolValue];
                daemonAx = [perms[@"accessibility"] boolValue];
            }

            NSInteger pairStatus = 0;
            NSDictionary *pairing = [self syncLocalHttpJsonPath:@"/pairing"
                                                         method:@"GET"
                                                          token:token
                                                     statusCode:&pairStatus];
            if (pairStatus == 200 && pairing != nil) {
                NSArray *urls = [pairing[@"urls"] isKindOfClass:[NSArray class]] ? pairing[@"urls"] : nil;
                NSString *host = [pairing[@"host"] isKindOfClass:[NSString class]] ? pairing[@"host"] : @"";
                NSString *pin = [pairing[@"pin"] isKindOfClass:[NSString class]] ? pairing[@"pin"] : @"";
                if (urls.count > 0) {
                    const char *ptrs[32];
                    size_t ucnt = 0u;
                    for (id item in urls) {
                        if ([item isKindOfClass:[NSString class]] && [(NSString *)item length] > 0 && ucnt < 32u) {
                            ptrs[ucnt++] = [(NSString *)item UTF8String];
                        }
                    }
                    if (ucnt > 0u) {
                        char linkBuf[4096];
                        linkBuf[0] = '\0';
                        const char *hostC = host.length > 0 ? host.UTF8String : _cfg.host_name;
                        const char *pinC = (pin.length == 64) ? pin.UTF8String : "";
                        if (pairing_build_link(hostC, ptrs, ucnt, token.UTF8String, pinC, linkBuf, sizeof(linkBuf))) {
                            livePairLink = [NSString stringWithUTF8String:linkBuf];
                        }
                    }
                }
            }

            if (fetchPairCode && !cachedCodeValid) {
                NSInteger codeStatus = 0;
                NSDictionary *codeResp = [self syncLocalHttpJsonPath:@"/api/pair/code"
                                                              method:@"POST"
                                                               token:token
                                                          statusCode:&codeStatus];
                if (codeStatus == 200 && codeResp != nil) {
                    NSString *c = [codeResp[@"code"] isKindOfClass:[NSString class]] ? codeResp[@"code"] : @"";
                    NSString *f = [codeResp[@"formatted"] isKindOfClass:[NSString class]] ? codeResp[@"formatted"] : @"";
                    NSNumber *ttl = [codeResp[@"expiresInSec"] isKindOfClass:[NSNumber class]] ? codeResp[@"expiresInSec"] : @0;
                    if (c.length == 6 && ttl.intValue > 0) {
                        newCode = c;
                        newFormatted = f.length > 0 ? f : [NSString stringWithFormat:@"%@ %@",
                                                           [c substringToIndex:3], [c substringFromIndex:3]];
                        newExpiresAtMs = monotonic_ms() + (uint64_t)ttl.intValue * 1000u;
                    }
                }
            }
        } else {
            int localPort = _cfg.port > 0 ? _cfg.port : DEFAULT_PORT;
            daemonRunning = (cpStatus == 401 || cpStatus == 403 || fc_local_port_listening(localPort)) ? YES : NO;
            if (!daemonRunning) {
                clearPairCode = YES;
            }
        }
    }

    dispatch_async(dispatch_get_main_queue(), ^{
        self->_cachedDaemonRunning = daemonRunning;
        self->_cachedHasDaemonPerms = hasDaemonPerms;
        self->_cachedDaemonScreenRec = daemonScreenRec;
        self->_cachedDaemonAccessibility = daemonAx;
        if (livePairLink.length > 0) {
            self->_cachedLivePairLink = livePairLink;
        }
        if (clearPairCode) {
            self->_cachedPairCode = @"";
            self->_cachedPairCodeFormatted = @"";
            self->_cachedPairCodeExpiresAtMs = 0u;
        } else if (newCode.length == 6) {
            self->_cachedPairCode = newCode;
            self->_cachedPairCodeFormatted = newFormatted ?: @"";
            self->_cachedPairCodeExpiresAtMs = newExpiresAtMs;
        }
        if (daemonRunning) {
            (void)[self ensureThisMacServerSeededAndNotify:YES];
        }
        [self pushMacOnboardingStateToWebView];
    });
}

- (void)refreshMacOnboardingStateAsyncFetchPairCode:(BOOL)fetchPairCode forceNewCode:(BOOL)forceNewCode {
    if (!forceNewCode && _onboardingRefreshInFlight.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (forceNewCode) {
        _onboardingRefreshInFlight.store(true, std::memory_order_release);
    }
    uint64_t nowMs = monotonic_ms();
    BOOL cachedCodeValid = (!forceNewCode &&
                            _cachedPairCode.length == 6 &&
                            _cachedPairCodeExpiresAtMs > nowMs + 30000u);
    __weak FcMacAppController *weakSelf = self;
    dispatch_async(_onboardingQueue, ^{
        FcMacAppController *strong = weakSelf;
        if (!strong) return;
        [strong probeDaemonAndPublishOnOnboardingQueueFetchPairCode:fetchPairCode
                                                    cachedCodeValid:cachedCodeValid];
        strong->_onboardingRefreshInFlight.store(false, std::memory_order_release);
    });
}

- (void)ensureMacDaemonAsyncForceReload:(BOOL)forceReload fetchPairCode:(BOOL)fetchPairCode {
    __weak FcMacAppController *weakSelf = self;
    dispatch_async(_onboardingQueue, ^{
        FcMacAppController *strong = weakSelf;
        if (!strong) return;
        FcMacSelfSetupResult setupRes;
        std::memset(&setupRes, 0, sizeof(setupRes));
        (void)fc_macos_ensure_self_setup_fs(strong->_cfg.home_dir, NULL, NULL, &setupRes);

        if (!setupRes.in_read_only_volume && strong->_hub == NULL && setupRes.plist_ready) {
            int localPort = strong->_cfg.port > 0 ? strong->_cfg.port : DEFAULT_PORT;
            BOOL loaded = fc_launchctl_is_loaded() ? YES : NO;
            BOOL listening = fc_local_port_listening(localPort) ? YES : NO;
            BOOL doBootstrap = (!loaded || forceReload || setupRes.plist_written || !listening);
            if (doBootstrap) {
                if (!loaded || forceReload || setupRes.plist_written) {
                    (void)fc_launchctl_bootstrap_plist(setupRes.plist_path,
                                                       (forceReload || setupRes.plist_written) ? true : false);
                } else {
                    (void)fc_launchctl_kickstart_daemon(setupRes.plist_path);
                }
                for (int i = 0; i < 14; ++i) {
                    usleep(250000);
                    NSString *tok = [strong readLocalTokenString];
                    if (tok.length >= 32 && fc_local_port_listening(localPort)) {
                        NSInteger st = 0;
                        (void)[strong syncLocalHttpJsonPath:@"/api/control-panel"
                                                     method:@"GET"
                                                      token:tok
                                                 statusCode:&st];
                        if (st == 200) break;
                    }
                }
            }
        }
        [strong probeDaemonAndPublishOnOnboardingQueueFetchPairCode:fetchPairCode
                                                    cachedCodeValid:NO];
    });
}

- (void)restartMacDaemonAsync {
    _screenRecordingRequested = NO;
    _cachedPairCode = @"";
    _cachedPairCodeFormatted = @"";
    _cachedPairCodeExpiresAtMs = 0u;
    __weak FcMacAppController *weakSelf = self;
    dispatch_async(_onboardingQueue, ^{
        FcMacAppController *strong = weakSelf;
        if (!strong) return;
        FcMacSelfSetupResult setupRes;
        std::memset(&setupRes, 0, sizeof(setupRes));
        (void)fc_macos_ensure_self_setup_fs(strong->_cfg.home_dir, NULL, NULL, &setupRes);
        if (!setupRes.in_read_only_volume && strong->_hub == NULL) {
            (void)fc_launchctl_kickstart_daemon(setupRes.plist_path);
            int localPort = strong->_cfg.port > 0 ? strong->_cfg.port : DEFAULT_PORT;
            for (int i = 0; i < 14; ++i) {
                usleep(250000);
                NSString *tok = [strong readLocalTokenString];
                if (tok.length >= 32 && fc_local_port_listening(localPort)) {
                    NSInteger st = 0;
                    (void)[strong syncLocalHttpJsonPath:@"/api/control-panel"
                                                 method:@"GET"
                                                  token:tok
                                             statusCode:&st];
                    if (st == 200) break;
                }
            }
        }
        [strong probeDaemonAndPublishOnOnboardingQueueFetchPairCode:YES
                                                    cachedCodeValid:NO];
    });
}

- (void)onMenuCopyLocalPairLink:(id)sender {
    (void)sender;
    NSString *link = (_cachedLivePairLink.length > 0)
        ? _cachedLivePairLink
        : [self buildLocalPairLinkFallback];
    if (link.length > 0) {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:link forType:NSPasteboardTypeString];
        if (_webView) {
            [_webView evaluateJavaScript:@"if (typeof toast === 'function') toast('Copied Pairing Link');"
                       completionHandler:nil];
        }
    }
}

/* =========================================================================
 * WKNavigationDelegate & WKUIDelegate
 * ========================================================================= */

static bool fc_is_external_http_url(NSURL *url) {
    if (!url || url.host.length == 0) return false;
    NSString *scheme = url.scheme.lowercaseString;
    return [scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"];
}

- (void)webView:(WKWebView *)webView
decidePolicyForNavigationAction:(WKNavigationAction *)navigationAction
decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
    (void)webView;
    NSURL *url = navigationAction.request.URL;
    NSString *scheme = url.scheme.lowercaseString ?: @"";
    NSString *appScheme = [NSString stringWithUTF8String:kFcAppScheme];

    if ([scheme isEqualToString:appScheme]) {
        decisionHandler(WKNavigationActionPolicyAllow);
        return;
    }
    if (fc_is_external_http_url(url) &&
        (navigationAction.navigationType == WKNavigationTypeLinkActivated ||
         navigationAction.targetFrame == nil)) {
        [[NSWorkspace sharedWorkspace] openURL:url];
        decisionHandler(WKNavigationActionPolicyCancel);
        return;
    }
    decisionHandler(WKNavigationActionPolicyCancel);
}

- (WKWebView *)webView:(WKWebView *)webView
createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
   forNavigationAction:(WKNavigationAction *)navigationAction
        windowFeatures:(WKWindowFeatures *)windowFeatures {
    (void)webView; (void)configuration; (void)windowFeatures;
    NSURL *url = navigationAction.request.URL;
    if (fc_is_external_http_url(url)) {
        [[NSWorkspace sharedWorkspace] openURL:url];
    }
    return nil;
}

- (void)webView:(WKWebView *)webView didStartProvisionalNavigation:(WKNavigation *)navigation {
    (void)webView; (void)navigation;
    _webLoaded = NO;
    [self closeAllWebSockets];
}

- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation {
    (void)webView; (void)navigation;
    _webLoaded = YES;
    [self bonjourNotifyUpdated];
    [self pushMacOnboardingStateToWebView];
    if (_pendingIntent != nil) {
        NSDictionary *pending = _pendingIntent;
        _pendingIntent = nil;
        [self evalJsWithB64Fn:@"__fcDeliverIntent" jsonObject:pending];
    }
}

- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView {
    _webLoaded = NO;
    [self closeAllWebSockets];
    if (webView) {
        [self loadPersistedState];
        [self rebuildPinIndex];
        WKUserContentController *ucc = webView.configuration.userContentController;
        [ucc removeAllUserScripts];
        [ucc addUserScript:[self makeFreshBridgeUserScript]];
        if (webView.URL) {
            [webView reload];
        } else {
            NSURL *entryUrl = [NSURL URLWithString:@"fcapp://app/index.html"];
            [webView loadRequest:[NSURLRequest requestWithURL:entryUrl]];
        }
    }
}

/* =========================================================================
 * WKScriptMessageHandler (fcNative + fcFetch)
 * ========================================================================= */

- (void)userContentController:(WKUserContentController *)userContentController
      didReceiveScriptMessage:(WKScriptMessage *)message {
    (void)userContentController;
    if (![message.body isKindOfClass:[NSDictionary class]]) return;
    NSDictionary *body = (NSDictionary *)message.body;

    if ([message.name isEqualToString:@"fcFetch"]) {
        [self handleJsFetch:body];
        return;
    }

    if (![message.name isEqualToString:@"fcNative"]) return;
    NSString *op = [body[@"op"] isKindOfClass:[NSString class]] ? body[@"op"] : @"";

    if ([op isEqualToString:@"setServers"]) {
        NSString *j = [body[@"json"] isKindOfClass:[NSString class]] ? body[@"json"] : @"[]";
        id parsed = json_decode_ns(j);
        if ([parsed isKindOfClass:[NSArray class]]) {
            _servers = [NSMutableArray arrayWithArray:(NSArray *)parsed];
            write_file_string_0600(_serversPath, j);
            [self rebuildPinIndex];
            [self bonjourNotifyUpdated];
            [self evalJsWithB64Fn:@"__fcSetLocalServerId"
                       jsonObject:@{ @"id" : [self detectLocalServerId] }];
        }
    } else if ([op isEqualToString:@"setScreenPrefs"]) {
        NSString *j = [body[@"json"] isKindOfClass:[NSString class]] ? body[@"json"] : @"{}";
        id parsed = json_decode_ns(j);
        if ([parsed isKindOfClass:[NSDictionary class]]) {
            BOOL prevAndroidAudio = [_screenPrefs[@"streamAudioAndroid"] boolValue];
            _screenPrefs = [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)parsed];
            if (_screenPrefs[@"streamAudioAndroid"] == nil) {
                _screenPrefs[@"streamAudioAndroid"] = @(prevAndroidAudio);
            }
            if (_onboardingDismissed) {
                _screenPrefs[@"onboardingDismissed"] = @YES;
            }
            write_file_string_0600(_prefsPath, json_encode_ns(_screenPrefs, j));
            if (_screenPrefs[@"cursorHighlight"] != nil) {
                fc_mac_viewer_set_cursor_highlight([_screenPrefs[@"cursorHighlight"] boolValue]);
            }
            if (_screenPrefs[@"autoSyncClipboard"] != nil) {
                fc_mac_viewer_set_sync_clipboard([_screenPrefs[@"autoSyncClipboard"] boolValue]);
            }
            if (_screenPrefs[@"streamAudio"] != nil) {
                fc_mac_viewer_set_stream_audio([_screenPrefs[@"streamAudio"] boolValue]);
            }
            if (_screenPrefs[@"streamAudioAndroid"] != nil) {
                fc_mac_viewer_set_stream_audio_android([_screenPrefs[@"streamAudioAndroid"] boolValue]);
            }
        }
    } else if ([op isEqualToString:@"refreshMacOnboardingState"]) {
        BOOL forceNew = [body[@"forceNewCode"] boolValue];
        [self refreshMacOnboardingStateAsyncFetchPairCode:YES forceNewCode:forceNew];
    } else if ([op isEqualToString:@"requestScreenRecording"]) {
        _screenRecordingRequested = YES;
        (void)CGRequestScreenCaptureAccess();
        NSURL *paneUrl = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"];
        if (paneUrl) {
            [[NSWorkspace sharedWorkspace] openURL:paneUrl];
        }
        [self pushMacOnboardingStateToWebView];
        [self refreshMacOnboardingStateAsyncFetchPairCode:YES forceNewCode:NO];
    } else if ([op isEqualToString:@"requestAccessibility"]) {
        NSDictionary *axOpts = @{ (__bridge NSString *)kAXTrustedCheckOptionPrompt : @YES };
        (void)AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)axOpts);
        NSURL *paneUrl = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"];
        if (paneUrl) {
            [[NSWorkspace sharedWorkspace] openURL:paneUrl];
        }
        [self pushMacOnboardingStateToWebView];
        [self refreshMacOnboardingStateAsyncFetchPairCode:YES forceNewCode:NO];
    } else if ([op isEqualToString:@"ensureMacDaemon"]) {
        [self ensureMacDaemonAsyncForceReload:NO fetchPairCode:YES];
    } else if ([op isEqualToString:@"restartMacDaemon"]) {
        [self restartMacDaemonAsync];
    } else if ([op isEqualToString:@"dismissMacOnboarding"]) {
        _onboardingDismissed = YES;
        _screenPrefs[@"onboardingDismissed"] = @YES;
        write_file_string_0600(_prefsPath, json_encode_ns(_screenPrefs, @"{}"));
    } else if ([op isEqualToString:@"setNotificationPrefs"]) {
        NSString *j = [body[@"json"] isKindOfClass:[NSString class]] ? body[@"json"] : @"{}";
        id parsed = json_decode_ns(j);
        if ([parsed isKindOfClass:[NSDictionary class]]) {
            _notifyPrefs = [NSMutableDictionary dictionaryWithDictionary:(NSDictionary *)parsed];
            write_file_string_0600(_notifyPrefsPath, j);
        }
    } else if ([op isEqualToString:@"prepareRelayPairing"]) {
        NSString *urlStr = [body[@"url"] isKindOfClass:[NSString class]] ? body[@"url"] : @"";
        NSString *pin = [body[@"pin"] isKindOfClass:[NSString class]] ? body[@"pin"] : @"";
        NSString *orig = normalize_origin_ns(urlStr);
        pthread_mutex_lock(&_pinMu);
        _stagedOrigin = orig;
        _stagedPin = (pin.length == 64) ? pin.lowercaseString : nil;
        pthread_mutex_unlock(&_pinMu);
    } else if ([op isEqualToString:@"clearRelayPairing"]) {
        pthread_mutex_lock(&_pinMu);
        _stagedOrigin = nil;
        _stagedPin = nil;
        pthread_mutex_unlock(&_pinMu);
    } else if ([op isEqualToString:@"openRelaySocket"]) {
        NSString *sid = [body[@"id"] isKindOfClass:[NSString class]] ? body[@"id"] : @"";
        NSString *serverId = [body[@"serverId"] isKindOfClass:[NSString class]] ? body[@"serverId"] : @"";
        NSString *base = [body[@"base"] isKindOfClass:[NSString class]] ? body[@"base"] : @"";
        [self openNativeWebSocket:sid serverId:serverId base:base];
    } else if ([op isEqualToString:@"sendRelaySocket"]) {
        NSString *sid = [body[@"id"] isKindOfClass:[NSString class]] ? body[@"id"] : @"";
        NSString *text = [body[@"text"] isKindOfClass:[NSString class]] ? body[@"text"] : @"";
        FcNativeWsEntry *entry = (sid.length > 0) ? _wsTasks[sid] : nil;
        NSURLSessionWebSocketTask *task = entry ? entry->task : nil;
        if (entry && !entry->closed.load(std::memory_order_acquire) && task) {
            __weak FcMacAppController *weakSelf = self;
            __weak FcNativeWsEntry *weakEntry = entry;
            [task sendMessage:[[NSURLSessionWebSocketMessage alloc] initWithString:text]
            completionHandler:^(NSError *err) {
                if (!err) return;
                dispatch_async(dispatch_get_main_queue(), ^{
                    FcMacAppController *st = weakSelf;
                    FcNativeWsEntry *e = weakEntry;
                    if (st && e && !e->closed.load(std::memory_order_acquire) && e->task == task) {
                        [st teardownWebSocketEntry:e
                                         closeCode:NSURLSessionWebSocketCloseCodeInvalid
                                          notifyJs:YES];
                    } else {
                        [task cancel];
                    }
                });
            }];
        }
    } else if ([op isEqualToString:@"closeRelaySocket"]) {
        NSString *sid = [body[@"id"] isKindOfClass:[NSString class]] ? body[@"id"] : @"";
        FcNativeWsEntry *entry = (sid.length > 0) ? _wsTasks[sid] : nil;
        if (entry) {
            [self teardownWebSocketEntry:entry
                               closeCode:NSURLSessionWebSocketCloseCodeNormalClosure
                                notifyJs:NO];
        }
    } else if ([op isEqualToString:@"openScreen"]) {
        NSString *j = [body[@"json"] isKindOfClass:[NSString class]] ? body[@"json"] : @"{}";
        [self handleOpenScreenJson:j];
    } else if ([op isEqualToString:@"copy"]) {
        NSString *text = [body[@"text"] isKindOfClass:[NSString class]] ? body[@"text"] : @"";
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:text forType:NSPasteboardTypeString];
    }
}

/* =========================================================================
 * Pinned HTTP Fetch Bridge (window.fetch -> NSURLSession)
 * ========================================================================= */

- (void)handleJsFetch:(NSDictionary *)reqDict {
    NSNumber *reqId = [reqDict[@"id"] isKindOfClass:[NSNumber class]] ? reqDict[@"id"] : @0;
    NSString *urlStr = [reqDict[@"url"] isKindOfClass:[NSString class]] ? reqDict[@"url"] : @"";
    NSString *method = [reqDict[@"method"] isKindOfClass:[NSString class]] ? reqDict[@"method"] : @"GET";
    NSDictionary *hdrs = [reqDict[@"headers"] isKindOfClass:[NSDictionary class]] ? reqDict[@"headers"] : nil;
    NSString *bodyB64 = [reqDict[@"bodyBase64"] isKindOfClass:[NSString class]] ? reqDict[@"bodyBase64"] : @"";
    BOOL pinExchange = [reqDict[@"pinExchange"] boolValue];

    NSURL *url = [NSURL URLWithString:urlStr];
    if (!url) {
        [self evalJsWithB64Fn:@"__fcFetchResolve"
                   jsonObject:@{ @"id" : reqId, @"error" : @"Invalid URL" }];
        return;
    }

    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url
                                                       cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                   timeoutInterval:15.0];
    req.HTTPMethod = method;
    for (NSString *k in hdrs) {
        id v = hdrs[k];
        if ([k isKindOfClass:[NSString class]] && [v isKindOfClass:[NSString class]]) {
            [req setValue:(NSString *)v forHTTPHeaderField:k];
        }
    }
    if (bodyB64.length > 0) {
        NSData *bodyData = [[NSData alloc] initWithBase64EncodedString:bodyB64 options:0];
        if (bodyData) req.HTTPBody = bodyData;
    }

    NSURLSession *targetSession = _netSession;
    FcPinExchangeDelegate *exDel = nil;
    BOOL oneShot = NO;
    if (pinExchange && [url.path isEqualToString:@"/api/pair/exchange"]) {
        NSURLSessionConfiguration *ecfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        ecfg.timeoutIntervalForRequest = 10.0;
        ecfg.timeoutIntervalForResource = 12.0;
        exDel = [[FcPinExchangeDelegate alloc] init];
        targetSession = [NSURLSession sessionWithConfiguration:ecfg delegate:exDel delegateQueue:nil];
        oneShot = YES;
    }

    __weak FcMacAppController *weakSelf = self;
    NSURLSessionDataTask *task =
        [targetSession dataTaskWithRequest:req
                         completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
                             FcMacAppController *strong = weakSelf;
                             if (!strong) return;
                             if (error) {
                                 [strong evalJsWithB64Fn:@"__fcFetchResolve"
                                              jsonObject:@{
                                                  @"id" : reqId,
                                                  @"error" : error.localizedDescription ?: @"Network Error"
                                              }];
                                 return;
                             }
                             NSInteger status = 200;
                             NSMutableDictionary *rh = [NSMutableDictionary dictionary];
                             if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
                                 NSHTTPURLResponse *hr = (NSHTTPURLResponse *)response;
                                 status = hr.statusCode;
                                 for (id k in hr.allHeaderFields) {
                                     id v = hr.allHeaderFields[k];
                                     if ([k isKindOfClass:[NSString class]] && [v isKindOfClass:[NSString class]]) {
                                         rh[(NSString *)k] = (NSString *)v;
                                     }
                                 }
                             }
                             if (exDel.capturedPeerPin.length == 64) {
                                 rh[@"X-FC-Peer-Pin"] = exDel.capturedPeerPin;
                             }
                             NSString *b64 = data.length > 0 ? [data base64EncodedStringWithOptions:0] : @"";
                             [strong evalJsWithB64Fn:@"__fcFetchResolve"
                                          jsonObject:@{
                                              @"id" : reqId,
                                              @"status" : @(status),
                                              @"statusText" : [NSHTTPURLResponse localizedStringForStatusCode:status] ?: @"",
                                              @"headers" : rh,
                                              @"bodyBase64" : b64
                                          }];
                         }];
    [task resume];
    if (oneShot) {
        [targetSession finishTasksAndInvalidate];
    }
}

/* =========================================================================
 * Pinned WebSocket Bridge (PinnedRelaySocket -> NSURLSessionWebSocketTask)
 * ========================================================================= */

- (void)teardownWebSocketEntry:(FcNativeWsEntry *)entry
                     closeCode:(NSURLSessionWebSocketCloseCode)closeCode
                      notifyJs:(BOOL)notifyJs {
    if (!entry) return;
    [entry cancelTimers];
    bool wasClosed = entry->closed.exchange(true, std::memory_order_acq_rel);
    entry->pingInFlight = NO;

    NSString *sid = entry->socketId;
    if (sid.length > 0 && _wsTasks[sid] == entry) {
        [_wsTasks removeObjectForKey:sid];
    }

    NSURLSessionWebSocketTask *t = entry->task;
    entry->task = nil;
    if (t) {
        if (closeCode != NSURLSessionWebSocketCloseCodeInvalid) {
            [t cancelWithCloseCode:closeCode reason:nil];
        }
        /* Always hard-cancel the task so CFNetwork closes the underlying TCP socket immediately
         * instead of keeping an orphaned socket alive replying to server pings. */
        [t cancel];
    }

    if (notifyJs && !wasClosed && sid.length > 0) {
        [self evalJsWithB64Fn:@"__fcRelaySocketEvent"
                   jsonObject:@{ @"id" : sid, @"event" : @"close" }];
    }
}

- (void)closeAllWebSockets {
    NSArray<FcNativeWsEntry *> *entries = _wsTasks.allValues;
    [_wsTasks removeAllObjects];
    for (FcNativeWsEntry *entry in entries) {
        [self teardownWebSocketEntry:entry
                           closeCode:NSURLSessionWebSocketCloseCodeGoingAway
                            notifyJs:NO];
    }
}

- (void)startOpenTimeoutForEntry:(FcNativeWsEntry *)entry {
    if (!entry || entry->closed.load(std::memory_order_acquire)) return;
    if (entry->openTimeoutTimer) {
        dispatch_source_cancel(entry->openTimeoutTimer);
        entry->openTimeoutTimer = nil;
    }
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    if (!timer) return;
    dispatch_source_set_timer(timer,
                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)(15 * NSEC_PER_SEC)),
                              DISPATCH_TIME_FOREVER,
                              (uint64_t)(500 * NSEC_PER_MSEC));
    __weak FcMacAppController *weakSelf = self;
    __weak FcNativeWsEntry *weakEntry = entry;
    dispatch_source_set_event_handler(timer, ^{
        FcMacAppController *strong = weakSelf;
        FcNativeWsEntry *e = weakEntry;
        if (!strong || !e || e->closed.load(std::memory_order_acquire) || e->opened) return;
        [strong teardownWebSocketEntry:e
                             closeCode:NSURLSessionWebSocketCloseCodeInvalid
                              notifyJs:YES];
    });
    entry->openTimeoutTimer = timer;
    dispatch_resume(timer);
}

- (void)startPingTimerForEntry:(FcNativeWsEntry *)entry {
    if (!entry || entry->closed.load(std::memory_order_acquire)) return;
    if (entry->pingTimer) {
        dispatch_source_cancel(entry->pingTimer);
        entry->pingTimer = nil;
    }
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    if (!timer) return;
    /* 25 s native WebSocket ping interval (matches Android OkHttp pingInterval=25s). */
    dispatch_source_set_timer(timer,
                              dispatch_time(DISPATCH_TIME_NOW, (int64_t)(25 * NSEC_PER_SEC)),
                              (uint64_t)(25 * NSEC_PER_SEC),
                              (uint64_t)(1 * NSEC_PER_SEC));
    __weak FcMacAppController *weakSelf = self;
    __weak FcNativeWsEntry *weakEntry = entry;
    dispatch_source_set_event_handler(timer, ^{
        FcMacAppController *strong = weakSelf;
        FcNativeWsEntry *e = weakEntry;
        if (!strong || !e || e->closed.load(std::memory_order_acquire) || !e->task) return;
        if (e->pingInFlight) {
            [strong teardownWebSocketEntry:e
                                 closeCode:NSURLSessionWebSocketCloseCodeInvalid
                                  notifyJs:YES];
            return;
        }
        e->pingInFlight = YES;
        if (e->pongTimeoutTimer) {
            dispatch_source_cancel(e->pongTimeoutTimer);
            e->pongTimeoutTimer = nil;
        }
        dispatch_source_t pto = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        if (pto) {
            dispatch_source_set_timer(pto,
                                      dispatch_time(DISPATCH_TIME_NOW, (int64_t)(10 * NSEC_PER_SEC)),
                                      DISPATCH_TIME_FOREVER,
                                      (uint64_t)(500 * NSEC_PER_MSEC));
            dispatch_source_set_event_handler(pto, ^{
                FcMacAppController *st2 = weakSelf;
                FcNativeWsEntry *e2 = weakEntry;
                if (!st2 || !e2 || e2->closed.load(std::memory_order_acquire) || !e2->pingInFlight) return;
                [st2 teardownWebSocketEntry:e2
                                  closeCode:NSURLSessionWebSocketCloseCodeInvalid
                                   notifyJs:YES];
            });
            e->pongTimeoutTimer = pto;
            dispatch_resume(pto);
        }
        NSURLSessionWebSocketTask *t = e->task;
        [t sendPingWithPongReceiveHandler:^(NSError *err) {
            dispatch_async(dispatch_get_main_queue(), ^{
                FcMacAppController *st2 = weakSelf;
                FcNativeWsEntry *e2 = weakEntry;
                if (!st2 || !e2 || e2->closed.load(std::memory_order_acquire) || e2->task != t) return;
                e2->pingInFlight = NO;
                if (e2->pongTimeoutTimer) {
                    dispatch_source_cancel(e2->pongTimeoutTimer);
                    e2->pongTimeoutTimer = nil;
                }
                if (err) {
                    [st2 teardownWebSocketEntry:e2
                                      closeCode:NSURLSessionWebSocketCloseCodeInvalid
                                       notifyJs:YES];
                }
            });
        }];
    });
    entry->pingTimer = timer;
    dispatch_resume(timer);
}

- (void)openNativeWebSocket:(NSString *)socketId serverId:(NSString *)serverId base:(NSString *)base {
    if (socketId.length == 0) return;

    /* Cancel any existing socket stored under the same socketId before opening a replacement. */
    FcNativeWsEntry *existing = _wsTasks[socketId];
    if (existing) {
        [self teardownWebSocketEntry:existing
                           closeCode:NSURLSessionWebSocketCloseCodeNormalClosure
                            notifyJs:NO];
    }

    NSDictionary *srv = nil;
    for (NSDictionary *s in _servers) {
        if ([s[@"id"] isKindOfClass:[NSString class]] && [s[@"id"] isEqualToString:serverId]) {
            srv = s;
            break;
        }
    }
    NSString *token = [srv[@"token"] isKindOfClass:[NSString class]] ? srv[@"token"] : @"";
    if (!srv || token.length == 0 || base.length == 0 || !_wsSession) {
        [self evalJsWithB64Fn:@"__fcRelaySocketEvent"
                   jsonObject:@{ @"id" : socketId, @"event" : @"close" }];
        return;
    }

    NSString *wsBase = base;
    if ([wsBase hasPrefix:@"https://"]) {
        wsBase = [@"wss://" stringByAppendingString:[wsBase substringFromIndex:8]];
    } else if ([wsBase hasPrefix:@"http://"]) {
        wsBase = [@"ws://" stringByAppendingString:[wsBase substringFromIndex:7]];
    }
    NSCharacterSet *allowed = [NSCharacterSet URLQueryAllowedCharacterSet];
    NSString *encTok = [token stringByAddingPercentEncodingWithAllowedCharacters:allowed] ?: token;
    NSURL *wsUrl = [NSURL URLWithString:[NSString stringWithFormat:@"%@/ws?t=%@", wsBase, encTok]];
    if (!wsUrl) {
        [self evalJsWithB64Fn:@"__fcRelaySocketEvent"
                   jsonObject:@{ @"id" : socketId, @"event" : @"close" }];
        return;
    }

    NSURLSessionWebSocketTask *task = [_wsSession webSocketTaskWithURL:wsUrl];
    task.maximumMessageSize = 8 * 1024 * 1024;
    task.taskDescription = socketId;

    FcNativeWsEntry *entry = [[FcNativeWsEntry alloc] init];
    entry->socketId = [socketId copy];
    entry->task = task;
    _wsTasks[socketId] = entry;

    [self startOpenTimeoutForEntry:entry];
    [task resume];
}

- (void)receiveLoopForWebSocket:(NSURLSessionWebSocketTask *)task entry:(FcNativeWsEntry *)entry {
    __weak FcMacAppController *weakSelf = self;
    __weak FcNativeWsEntry *weakEntry = entry;
    [task receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage *message, NSError *error) {
        if (error) {
            dispatch_async(dispatch_get_main_queue(), ^{
                FcMacAppController *st2 = weakSelf;
                FcNativeWsEntry *e2 = weakEntry;
                if (st2 && e2 && !e2->closed.load(std::memory_order_acquire) && e2->task == task) {
                    [st2 teardownWebSocketEntry:e2
                                      closeCode:NSURLSessionWebSocketCloseCodeInvalid
                                       notifyJs:YES];
                } else {
                    [task cancel];
                }
            });
            return;
        }
        NSString *text = nil;
        if (message.type == NSURLSessionWebSocketMessageTypeString) {
            text = message.string;
        } else if (message.data) {
            text = [[NSString alloc] initWithData:message.data encoding:NSUTF8StringEncoding];
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            FcMacAppController *st2 = weakSelf;
            FcNativeWsEntry *e2 = weakEntry;
            if (!st2 || !e2 || e2->closed.load(std::memory_order_acquire) || e2->task != task) {
                [task cancel];
                return;
            }
            NSString *sid = e2->socketId;
            if (text && sid.length > 0) {
                const NSUInteger kChunk = 128 * 1024;
                if (text.length <= kChunk) {
                    [st2 evalJsWithB64Fn:@"__fcRelaySocketEvent"
                              jsonObject:@{ @"id" : sid, @"event" : @"message", @"text" : text }];
                } else {
                    for (NSUInteger off = 0; off < text.length; off += kChunk) {
                        NSUInteger len = MIN(kChunk, text.length - off);
                        BOOL last = (off + len >= text.length);
                        [st2 evalJsWithB64Fn:@"__fcRelaySocketEvent"
                                  jsonObject:@{
                                      @"id" : sid,
                                      @"event" : @"chunk",
                                      @"text" : [text substringWithRange:NSMakeRange(off, len)],
                                      @"last" : @(last)
                                  }];
                    }
                }
            }
            if (!e2->closed.load(std::memory_order_acquire) && e2->task == task) {
                [st2 receiveLoopForWebSocket:task entry:e2];
            }
        });
    }];
}

- (void)URLSession:(NSURLSession *)session
     webSocketTask:(NSURLSessionWebSocketTask *)webSocketTask
didOpenWithProtocol:(NSString *)protocol {
    (void)session; (void)protocol;
    NSString *sid = webSocketTask.taskDescription;
    dispatch_async(dispatch_get_main_queue(), ^{
        FcNativeWsEntry *entry = (sid.length > 0) ? self->_wsTasks[sid] : nil;
        if (!entry || entry->closed.load(std::memory_order_acquire) || entry->task != webSocketTask) {
            [webSocketTask cancel];
            return;
        }
        entry->opened = YES;
        if (entry->openTimeoutTimer) {
            dispatch_source_cancel(entry->openTimeoutTimer);
            entry->openTimeoutTimer = nil;
        }
        [self startPingTimerForEntry:entry];
        [self evalJsWithB64Fn:@"__fcRelaySocketEvent"
                   jsonObject:@{ @"id" : sid, @"event" : @"open" }];
        [self receiveLoopForWebSocket:webSocketTask entry:entry];
    });
}

- (void)URLSession:(NSURLSession *)session
     webSocketTask:(NSURLSessionWebSocketTask *)webSocketTask
  didCloseWithCode:(NSURLSessionWebSocketCloseCode)closeCode
            reason:(NSData *)reason {
    (void)session; (void)closeCode; (void)reason;
    NSString *sid = webSocketTask.taskDescription;
    dispatch_async(dispatch_get_main_queue(), ^{
        FcNativeWsEntry *entry = (sid.length > 0) ? self->_wsTasks[sid] : nil;
        if (entry && entry->task == webSocketTask) {
            [self teardownWebSocketEntry:entry
                               closeCode:NSURLSessionWebSocketCloseCodeInvalid
                                notifyJs:YES];
        } else {
            [webSocketTask cancel];
        }
    });
}

- (void)URLSession:(NSURLSession *)session
              task:(NSURLSessionTask *)task
didCompleteWithError:(NSError *)error {
    (void)session; (void)error;
    if ([task isKindOfClass:[NSURLSessionWebSocketTask class]]) {
        NSString *sid = task.taskDescription;
        dispatch_async(dispatch_get_main_queue(), ^{
            FcNativeWsEntry *entry = (sid.length > 0) ? self->_wsTasks[sid] : nil;
            if (entry && entry->task == task) {
                [self teardownWebSocketEntry:entry
                                   closeCode:NSURLSessionWebSocketCloseCodeInvalid
                                    notifyJs:YES];
            } else {
                [task cancel];
            }
        });
    }
}

/* Shared SPKI TLS Challenge Verification For Both Fetch And WebSockets */

- (void)URLSession:(NSURLSession *)session
didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
 completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential * _Nullable))completionHandler {
    (void)session;
    if ([challenge.protectionSpace.authenticationMethod isEqualToString:NSURLAuthenticationMethodServerTrust]) {
        SecTrustRef trust = challenge.protectionSpace.serverTrust;
        NSURLProtectionSpace *ps = challenge.protectionSpace;
        NSString *host = ps.host.lowercaseString ?: @"";
        NSInteger port = ps.port > 0 ? ps.port : 443;
        NSString *orig = [NSString stringWithFormat:@"https://%@:%ld", host, (long)port];

        pthread_mutex_lock(&_pinMu);
        NSString *pin = _pinsByOrigin[orig];
        if (!pin && _stagedOrigin.length > 0 && [_stagedOrigin isEqualToString:orig] && _stagedPin.length == 64) {
            pin = _stagedPin;
        }
        pthread_mutex_unlock(&_pinMu);

        if (pin.length == 64 && trust != NULL) {
            if (fc_macos_trust_matches_spki_pin(trust, pin.UTF8String)) {
                completionHandler(NSURLSessionAuthChallengeUseCredential,
                                  [NSURLCredential credentialForTrust:trust]);
                return;
            }
            completionHandler(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
            return;
        }
    }
    completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
}

/* =========================================================================
 * Opening Native Full-Screen Remote Desktop Viewer From JS
 * ========================================================================= */

- (void)handleOpenScreenJson:(NSString *)jsonStr {
    id parsed = json_decode_ns(jsonStr);
    if (![parsed isKindOfClass:[NSDictionary class]]) return;
    NSDictionary *req = (NSDictionary *)parsed;
    NSString *serverId = [req[@"server"] isKindOfClass:[NSString class]] ? req[@"server"] : @"";
    NSString *base = [req[@"base"] isKindOfClass:[NSString class]] ? req[@"base"] : @"";

    NSDictionary *srv = nil;
    for (NSDictionary *s in _servers) {
        if ([s[@"id"] isKindOfClass:[NSString class]] && [s[@"id"] isEqualToString:serverId]) {
            srv = s;
            break;
        }
    }
    if (!srv) return;

    NSString *effectiveBase = base.length > 0 ? base :
        ([srv[@"url"] isKindOfClass:[NSString class]] ? srv[@"url"] : @"");
    NSString *token = [srv[@"token"] isKindOfClass:[NSString class]] ? srv[@"token"] : @"";
    NSString *pin = [srv[@"pin"] isKindOfClass:[NSString class]] ? srv[@"pin"] : @"";
    NSString *name = [srv[@"name"] isKindOfClass:[NSString class]] ? srv[@"name"] : @"Computer";
    NSString *platform = [srv[@"platform"] isKindOfClass:[NSString class]] ? srv[@"platform"] : @"";
    if (platform.length == 0 && [req[@"platform"] isKindOfClass:[NSString class]]) {
        platform = req[@"platform"];
    }
    if (effectiveBase.length == 0 || token.length == 0) return;

    BOOL isAndroid = [platform.lowercaseString isEqualToString:@"android"];

    FcMacViewerConfig vcfg;
    std::memset(&vcfg, 0, sizeof(vcfg));
    std::snprintf(vcfg.server_id, sizeof(vcfg.server_id), "%s", serverId.UTF8String);
    std::snprintf(vcfg.base_url, sizeof(vcfg.base_url), "%s", effectiveBase.UTF8String);
    std::snprintf(vcfg.token, sizeof(vcfg.token), "%s", token.UTF8String);
    if (pin.length == 64) {
        std::snprintf(vcfg.tls_pin, sizeof(vcfg.tls_pin), "%s", pin.lowercaseString.UTF8String);
    }
    std::snprintf(vcfg.host_name, sizeof(vcfg.host_name), "%s", name.UTF8String);
    if (platform.length > 0) {
        std::snprintf(vcfg.host_platform, sizeof(vcfg.host_platform), "%s", platform.lowercaseString.UTF8String);
    }
    std::snprintf(vcfg.data_dir, sizeof(vcfg.data_dir), "%s", _dataDir);
    vcfg.target_width = 0u;
    vcfg.target_height = 0u;
    vcfg.target_fps = 120u;
    vcfg.max_bitrate_kbps = isAndroid ? 24000u : 65000u;
    vcfg.codec = MD_CODEC_HEVC;
    vcfg.preset = MD_QUALITY_CRISP_TEXT;
    vcfg.open_fullscreen = isAndroid ? false : ((_screenPrefs[@"openFullScreen"] == nil) ? true : [_screenPrefs[@"openFullScreen"] boolValue]);
    vcfg.cursor_highlight = [_screenPrefs[@"cursorHighlight"] boolValue];
    vcfg.sync_clipboard = (_screenPrefs[@"autoSyncClipboard"] == nil) ? true : [_screenPrefs[@"autoSyncClipboard"] boolValue];
    vcfg.stream_audio = isAndroid
        ? [_screenPrefs[@"streamAudioAndroid"] boolValue]
        : [_screenPrefs[@"streamAudio"] boolValue];

    (void)fc_mac_viewer_open_window(&vcfg, mac_app_viewer_ui_cb, (__bridge void *)self);
}

- (void)mergeDiscoveredUrls:(NSArray *)urls forServerId:(NSString *)serverId {
    if (serverId.length == 0 || urls.count == 0) return;
    static const NSUInteger kMaxRelayAlts = 8u;
    NSInteger matchIdx = NSNotFound;
    for (NSUInteger i = 0; i < _servers.count; ++i) {
        NSDictionary *entry = _servers[i];
        if ([entry isKindOfClass:[NSDictionary class]] &&
            [entry[@"id"] isKindOfClass:[NSString class]] &&
            [entry[@"id"] isEqualToString:serverId]) {
            matchIdx = (NSInteger)i;
            break;
        }
    }
    if (matchIdx == NSNotFound) return;

    NSMutableDictionary *srv = [NSMutableDictionary dictionaryWithDictionary:_servers[(NSUInteger)matchIdx]];
    NSString *primaryUrl = [srv[@"url"] isKindOfClass:[NSString class]] ? srv[@"url"] : @"";
    NSString *primaryNorm = normalize_origin_ns(primaryUrl);
    NSString *pinRaw = [srv[@"pin"] isKindOfClass:[NSString class]] ? srv[@"pin"] : @"";
    BOOL requireHttps = (pinRaw.length == 64u) ||
                        [[primaryNorm lowercaseString] hasPrefix:@"https://"] ||
                        [[primaryUrl lowercaseString] hasPrefix:@"https://"];

    NSMutableArray<NSString *> *alts = [srv[@"alts"] isKindOfClass:[NSArray class]]
        ? [NSMutableArray arrayWithArray:(NSArray *)srv[@"alts"]]
        : [NSMutableArray array];
    NSMutableSet<NSString *> *seenNorm = [NSMutableSet set];
    if (primaryNorm.length > 0) [seenNorm addObject:primaryNorm];
    for (id existing in alts) {
        if ([existing isKindOfClass:[NSString class]]) {
            NSString *en = normalize_origin_ns((NSString *)existing);
            if (en.length > 0) [seenNorm addObject:en];
        }
    }

    NSMutableArray<NSString *> *added = [NSMutableArray array];
    for (id item in urls) {
        if (alts.count >= kMaxRelayAlts) break;
        if (![item isKindOfClass:[NSString class]]) continue;
        NSString *norm = normalize_origin_ns((NSString *)item);
        if (norm.length == 0 || [seenNorm containsObject:norm]) continue;
        NSURL *parsed = [NSURL URLWithString:norm];
        NSString *sch = parsed.scheme.lowercaseString ?: @"";
        NSString *host = parsed.host ?: @"";
        if (requireHttps) {
            if (![sch isEqualToString:@"https"]) continue;
        } else if (![sch isEqualToString:@"http"] && ![sch isEqualToString:@"https"]) {
            continue;
        }
        if (!is_tailscale_cgnat_ipv4(host.UTF8String)) continue;
        [seenNorm addObject:norm];
        [alts addObject:norm];
        [added addObject:norm];
    }
    if (added.count == 0) return;
    srv[@"alts"] = alts;
    _servers[(NSUInteger)matchIdx] = srv;
    write_file_string_0600(_serversPath, json_encode_ns(_servers, @"[]"));
    [self rebuildPinIndex];
    if (_webLoaded) {
        [self evalJsWithB64Fn:@"__fcMergeDiscoveredRelay"
                   jsonObject:@{ @"serverId" : serverId, @"alts" : added }];
    }
}

- (void)onViewerUiCovered:(BOOL)covered phase:(NSString *)phase error:(NSString *)error {
    /* On macOS, _mainWindow is a separate desktop window and must stay live and clickable
     * alongside viewer windows (never pause animations or Control Panel refresh with covered=true). */
    NSMutableDictionary *st = [NSMutableDictionary dictionaryWithDictionary:@{
        @"covered" : @NO,
        @"phase" : phase ?: @"idle"
    }];
    if (error.length > 0) {
        st[@"error"] = @{ @"message" : error };
    }
    _screenState = st;
    [self evalJsWithB64Fn:@"__fcScreenStateEvent" jsonObject:st];
    if (!covered) {
        if (_mainWindow && _mainWindow.isVisible) {
            [_mainWindow makeKeyAndOrderFront:nil];
        } else if ([phase isEqualToString:@"closed"] && !fc_mac_viewer_is_window_open()) {
            [NSApp terminate:nil];
        }
    }
}

/* =========================================================================
 * Bonjour (_fastcontrol._tcp.) Discovery Methods
 * ========================================================================= */

- (void)startBonjour {
    dispatch_async(_bonjourQueue, ^{
        if (self->_browseRef != NULL) return;
        DNSServiceErrorType err = DNSServiceBrowse(
            &self->_browseRef,
            0,
            kDNSServiceInterfaceIndexAny,
            "_fastcontrol._tcp",
            "local.",
            bonjour_browse_cb,
            (__bridge void *)self);
        if (err == kDNSServiceErr_NoError && self->_browseRef != NULL) {
            DNSServiceSetDispatchQueue(self->_browseRef, self->_bonjourQueue);
        } else {
            self->_browseRef = NULL;
        }
    });
}

- (void)stopBonjour {
    if (!_bonjourQueue) return;
    dispatch_sync(_bonjourQueue, ^{
        if (self->_browseRef != NULL) {
            DNSServiceRefDeallocate(self->_browseRef);
            self->_browseRef = NULL;
        }
        for (auto &kv : self->_discovered) {
            FcDiscoveredRelay *it = kv.second;
            if (it->resolve_ref) DNSServiceRefDeallocate(it->resolve_ref);
            if (it->addr_ref) DNSServiceRefDeallocate(it->addr_ref);
            delete it->resolve_ctx;
            delete it->addr_ctx;
            delete it;
        }
        self->_discovered.clear();
    });
}

- (void)bonjourServiceChanged:(BOOL)added
                         name:(const char *)name
                      regtype:(const char *)regtype
                       domain:(const char *)domain
                   ifaceIndex:(uint32_t)ifaceIndex {
    std::string key = std::string(name) + "|" + std::string(domain);
    if (!added) {
        auto it = _discovered.find(key);
        if (it != _discovered.end()) {
            if (it->second->resolve_ref) DNSServiceRefDeallocate(it->second->resolve_ref);
            if (it->second->addr_ref) DNSServiceRefDeallocate(it->second->addr_ref);
            delete it->second->resolve_ctx;
            delete it->second->addr_ctx;
            delete it->second;
            _discovered.erase(it);
            [self bonjourNotifyUpdated];
        }
        return;
    }

    if (_discovered.find(key) != _discovered.end()) return;
    FcDiscoveredRelay *item = new FcDiscoveredRelay();
    item->service_name = name;
    item->regtype = regtype;
    item->domain = domain;
    item->iface_index = ifaceIndex;
    item->port = 0u;
    item->use_tls = false;
    item->has_screen = false;
    item->has_voice = false;
    item->udp_port = 0u;
    item->resolve_ref = NULL;
    item->addr_ref = NULL;
    item->resolve_ctx = NULL;
    item->addr_ctx = NULL;
    _discovered[key] = item;

    FcBonjourCtx *bctx = new FcBonjourCtx{ self, key };
    item->resolve_ctx = bctx;
    DNSServiceErrorType err = DNSServiceResolve(&item->resolve_ref,
                                                0,
                                                ifaceIndex,
                                                name,
                                                regtype,
                                                domain,
                                                bonjour_resolve_cb,
                                                bctx);
    if (err == kDNSServiceErr_NoError && item->resolve_ref != NULL) {
        DNSServiceSetDispatchQueue(item->resolve_ref, _bonjourQueue);
    } else {
        item->resolve_ref = NULL;
        delete item->resolve_ctx;
        item->resolve_ctx = NULL;
    }
}

- (void)bonjourResolvedKey:(const std::string &)key
                ifaceIndex:(uint32_t)ifaceIndex
                hostTarget:(const char *)hostTarget
                      port:(uint16_t)port
                    txtLen:(uint16_t)txtLen
                 txtRecord:(const unsigned char *)txtRecord {
    std::string keyCopy = key;
    auto it = _discovered.find(keyCopy);
    if (it == _discovered.end()) return;
    FcDiscoveredRelay *item = it->second;
    item->host_target = hostTarget ? hostTarget : "";
    while (!item->host_target.empty() && item->host_target.back() == '.') {
        item->host_target.pop_back();
    }
    item->port = port;
    parse_txt_record(txtRecord, txtLen, item);

    if (item->resolve_ref) {
        DNSServiceRefDeallocate(item->resolve_ref);
        item->resolve_ref = NULL;
    }
    delete item->resolve_ctx;
    item->resolve_ctx = NULL;

    if (!item->host_target.empty() && item->addr_ref == NULL) {
        FcBonjourCtx *actx = new FcBonjourCtx{ self, keyCopy };
        item->addr_ctx = actx;
        DNSServiceErrorType err = DNSServiceGetAddrInfo(&item->addr_ref,
                                                        0,
                                                        ifaceIndex,
                                                        kDNSServiceProtocol_IPv4,
                                                        item->host_target.c_str(),
                                                        bonjour_addr_cb,
                                                        actx);
        if (err == kDNSServiceErr_NoError && item->addr_ref != NULL) {
            DNSServiceSetDispatchQueue(item->addr_ref, _bonjourQueue);
        } else {
            item->addr_ref = NULL;
            delete item->addr_ctx;
            item->addr_ctx = NULL;
        }
    }
    [self bonjourNotifyUpdated];
}

- (void)bonjourSetAddressForKey:(const std::string &)key ip:(const char *)ip {
    auto it = _discovered.find(key);
    if (it == _discovered.end()) return;
    FcDiscoveredRelay *item = it->second;
    item->ip_v4 = ip ? ip : "";
    if (item->addr_ref) {
        DNSServiceRefDeallocate(item->addr_ref);
        item->addr_ref = NULL;
    }
    delete item->addr_ctx;
    item->addr_ctx = NULL;
    [self bonjourNotifyUpdated];
}

- (NSArray<NSDictionary *> *)buildDiscoveredArraySnapshot {
    NSMutableArray<NSDictionary *> *out = [NSMutableArray array];

    /* Snapshot paired server fingerprints on main thread or safely. */
    NSMutableDictionary<NSString *, NSString *> *fpToServerId = [NSMutableDictionary dictionary];
    for (NSDictionary *s in _servers) {
        NSString *tok = [s[@"token"] isKindOfClass:[NSString class]] ? s[@"token"] : @"";
        NSString *sid = [s[@"id"] isKindOfClass:[NSString class]] ? s[@"id"] : @"";
        if (tok.length > 0 && sid.length > 0) {
            char fp[13];
            compute_token_fp12_str(tok.UTF8String, fp);
            if (fp[0]) fpToServerId[[NSString stringWithUTF8String:fp]] = sid;
        }
    }

    /* Copy discovered entries from bonjour queue if called off-queue. */
    std::vector<FcDiscoveredRelay> copies;
    std::vector<FcDiscoveredRelay> *copiesPtr = &copies;
    if (_bonjourQueue) {
        dispatch_sync(_bonjourQueue, ^{
            for (const auto &kv : self->_discovered) {
                if (kv.second->port > 0u) {
                    FcDiscoveredRelay c = *kv.second;
                    c.resolve_ref = NULL;
                    c.addr_ref = NULL;
                    c.resolve_ctx = NULL;
                    c.addr_ctx = NULL;
                    copiesPtr->push_back(c);
                }
            }
        });
    }

    for (const auto &it : copies) {
        const char *scheme = it.use_tls ? "https" : "http";
        std::string primaryHost = !it.ip_v4.empty() ? it.ip_v4 : it.host_target;
        if (primaryHost.empty()) continue;
        NSString *primaryUrl = [NSString stringWithFormat:@"%s://%s:%u",
                                scheme, primaryHost.c_str(), (unsigned)it.port];
        NSMutableArray *alts = [NSMutableArray array];
        if (!it.host_target.empty() && it.host_target != primaryHost) {
            [alts addObject:[NSString stringWithFormat:@"%s://%s:%u",
                             scheme, it.host_target.c_str(), (unsigned)it.port]];
        }
        if (is_tailscale_cgnat_ipv4(it.ts_ip.c_str())) {
            NSString *tsUrl = [NSString stringWithFormat:@"%s://%s:%u",
                               scheme, it.ts_ip.c_str(), (unsigned)it.port];
            if (tsUrl.length > 0 && ![tsUrl isEqualToString:primaryUrl] && ![alts containsObject:tsUrl]) {
                [alts addObject:tsUrl];
            }
        }
        NSString *fpNs = [NSString stringWithUTF8String:it.fp12.c_str()];
        NSString *matchedId = fpToServerId[fpNs] ?: @"";
        [out addObject:@{
            @"serverId" : matchedId,
            @"name" : [NSString stringWithUTF8String:it.service_name.c_str()],
            @"host" : [NSString stringWithUTF8String:it.host_target.c_str()],
            @"ip" : [NSString stringWithUTF8String:it.ip_v4.c_str()],
            @"url" : primaryUrl,
            @"alts" : alts,
            @"tls" : @(it.use_tls),
            @"screen" : @(it.has_screen),
            @"udpPort" : @(it.udp_port),
            @"fp" : fpNs,
            @"platform" : [NSString stringWithUTF8String:it.platform.c_str()]
        }];
    }
    return out;
}

- (void)bonjourNotifyUpdated {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!self->_webLoaded) return;
        NSArray<NSDictionary *> *arr = [self buildDiscoveredArraySnapshot];
        [self evalJsWithB64Fn:@"__fcUpdateDiscovered" jsonObject:arr];
    });
}

@end

static void mac_app_viewer_ui_cb(void *ctx, bool covered, const char *phase, const char *err) {
    FcMacAppController *ctrl = (__bridge FcMacAppController *)ctx;
    if (!ctrl) return;
    NSString *p = phase ? [NSString stringWithUTF8String:phase] : @"idle";
    NSString *e = err ? [NSString stringWithUTF8String:err] : @"";
    dispatch_async(dispatch_get_main_queue(), ^{
        [ctrl onViewerUiCovered:covered ? YES : NO phase:p error:e];
    });
}

int host_run_desktop_app(Hub *hub, ScreenHost *sh, const RelayConfig *cfg) {
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        FcMacAppController *ctrl = [[FcMacAppController alloc] initWithHub:hub
                                                                screenHost:sh
                                                                    config:cfg];
        [app setDelegate:ctrl];
        [app run];
        [app setDelegate:nil];
        return 0;
    }
}

/* =========================================================================
 * Dormant Accessory NSApplication Runloop For LaunchAgent / .app Daemon
 * Prevents macOS LaunchServices -600 when clicking FastControl.app while the
 * background daemon is running (0% idle CPU, zero Dock icon, zero WebView).
 * ========================================================================= */

@interface FcMacDaemonDelegate : NSObject <NSApplicationDelegate> {
    std::string _execPath;
    int _sigReadFd;
    dispatch_source_t _sigSource;
    pid_t _guiPid;
    dispatch_source_t _guiProcSource;
    bool _stopping;
}
- (instancetype)initWithExecPath:(const char *)execPath sigReadFd:(int)sigReadFd;
- (void)armSignalWatch;
- (void)cleanupSources;
@end

@implementation FcMacDaemonDelegate

- (instancetype)initWithExecPath:(const char *)execPath sigReadFd:(int)sigReadFd {
    self = [super init];
    if (self) {
        _execPath = execPath ? execPath : "";
        _sigReadFd = sigReadFd;
        _sigSource = nil;
        _guiPid = -1;
        _guiProcSource = nil;
        _stopping = false;
    }
    return self;
}

- (void)dealloc {
    [self cleanupSources];
}

- (void)cleanupSources {
    if (_sigSource != nil) {
        dispatch_source_cancel(_sigSource);
        _sigSource = nil;
    }
    if (_guiProcSource != nil) {
        dispatch_source_cancel(_guiProcSource);
        _guiProcSource = nil;
    }
    if (_guiPid > 0) {
        int status = 0;
        pid_t w = waitpid(_guiPid, &status, WNOHANG);
        if (w == _guiPid || (w < 0 && errno == ECHILD)) {
            _guiPid = -1;
        }
    }
}

- (void)activateRunningApp:(NSRunningApplication *)app {
    if (!app || app.terminated) return;
    if (@available(macOS 14.0, *)) {
        if (![app activateFromApplication:[NSRunningApplication currentApplication]
                                  options:NSApplicationActivateAllWindows]) {
            [app activateWithOptions:NSApplicationActivateAllWindows];
        }
    } else {
        [app activateWithOptions:NSApplicationActivateAllWindows];
    }
}

- (BOOL)tryActivateExistingGuiInstance {
    if (_guiPid > 0) {
        int status = 0;
        pid_t w = waitpid(_guiPid, &status, WNOHANG);
        if (w == _guiPid || (w < 0 && errno == ECHILD)) {
            if (_guiProcSource != nil) {
                dispatch_source_cancel(_guiProcSource);
                _guiProcSource = nil;
            }
            _guiPid = -1;
        } else {
            NSRunningApplication *child =
                [NSRunningApplication runningApplicationWithProcessIdentifier:_guiPid];
            if (child != nil && !child.terminated) {
                [self activateRunningApp:child];
                return YES;
            }
        }
    }

    NSString *bid = [[NSBundle mainBundle] bundleIdentifier];
    if (bid.length > 0) {
        pid_t selfPid = getpid();
        NSArray<NSRunningApplication *> *apps =
            [NSRunningApplication runningApplicationsWithBundleIdentifier:bid];
        for (NSRunningApplication *app in apps) {
            if (app.processIdentifier == selfPid || app.terminated) continue;
            if (app.activationPolicy == NSApplicationActivationPolicyRegular) {
                [self activateRunningApp:app];
                return YES;
            }
        }
    }
    return NO;
}

- (void)watchGuiChild:(pid_t)child {
    if (_guiProcSource != nil) {
        dispatch_source_cancel(_guiProcSource);
        _guiProcSource = nil;
    }
    _guiPid = child;
    __weak FcMacDaemonDelegate *weakSelf = self;
    dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC,
                                                   (uintptr_t)child,
                                                   DISPATCH_PROC_EXIT,
                                                   dispatch_get_main_queue());
    if (!src) {
        return;
    }
    _guiProcSource = src;
    dispatch_source_set_event_handler(src, ^{
        FcMacDaemonDelegate *strong = weakSelf;
        if (!strong) return;
        int status = 0;
        pid_t w = waitpid(child, &status, WNOHANG);
        if (w == child || (w < 0 && errno == ECHILD)) {
            if (strong->_guiPid == child) {
                strong->_guiPid = -1;
            }
            if (strong->_guiProcSource == src) {
                dispatch_source_cancel(src);
                strong->_guiProcSource = nil;
            }
        }
    });
    dispatch_resume(src);
}

- (void)launchOrActivateDesktopGui {
    if (_stopping || _execPath.empty()) return;
    if ([self tryActivateExistingGuiInstance]) {
        return;
    }

    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&fa) != 0) {
        return;
    }
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&fa);
        return;
    }

    int err = 0;
    err |= posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    err |= posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    err |= posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    /* POSIX_SPAWN_CLOEXEC_DEFAULT guarantees zero daemon sockets/pipes leak to the GUI child. */
    err |= posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);

    pid_t child = -1;
    if (err == 0) {
        char *argv_spawn[] = {
            const_cast<char *>(_execPath.c_str()),
            const_cast<char *>("-app"),
            NULL
        };
        if (posix_spawn(&child, _execPath.c_str(), &fa, &attr, argv_spawn, environ) != 0) {
            child = -1;
        }
    }
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);

    if (child > 0) {
        [self watchGuiChild:child];
    }
}

- (void)armSignalWatch {
    if (_sigReadFd < 0 || _sigSource != nil) return;

    __weak FcMacDaemonDelegate *weakSelf = self;
    dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ,
                                                   (uintptr_t)_sigReadFd,
                                                   0u,
                                                   dispatch_get_main_queue());
    if (!src) return;
    _sigSource = src;
    int fd = _sigReadFd;
    dispatch_source_set_event_handler(src, ^{
        FcMacDaemonDelegate *strong = weakSelf;
        if (!strong) return;
        uint8_t drain[32];
        while (read(fd, drain, sizeof(drain)) > 0) {
            /* Drain all queued signal wake bytes. */
        }
        strong->_stopping = true;
        [strong cleanupSources];
        [NSApp stop:nil];
        NSEvent *wakeEv = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                             location:NSZeroPoint
                                        modifierFlags:0
                                            timestamp:0
                                         windowNumber:0
                                              context:nil
                                              subtype:0
                                                data1:0
                                                data2:0];
        if (wakeEv) {
            [NSApp postEvent:wakeEv atStart:YES];
        }
    });
    dispatch_resume(src);
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    [self armSignalWatch];
}

- (BOOL)applicationShouldHandleReopen:(NSApplication *)sender hasVisibleWindows:(BOOL)flag {
    (void)sender;
    (void)flag;
    [self launchOrActivateDesktopGui];
    return NO;
}

@end

int host_run_daemon_loop(int sig_read_fd, const RelayConfig *cfg) {
    (void)cfg;
    if (sig_read_fd < 0) {
        return -1;
    }

    char raw_exe[PATH_MAX];
    uint32_t exe_sz = (uint32_t)sizeof(raw_exe);
    if (_NSGetExecutablePath(raw_exe, &exe_sz) != 0) {
        return -1;
    }
    char resolved_exe[PATH_MAX];
    const char *exec_path = realpath(raw_exe, resolved_exe) ? resolved_exe : raw_exe;
    if (!exec_path || std::strstr(exec_path, ".app/Contents/MacOS/") == NULL) {
        return -1;
    }

    CFDictionaryRef sess_dict = CGSessionCopyCurrentDictionary();
    if (!sess_dict) {
        return -1;
    }
    CFRelease(sess_dict);

    /* Set non-blocking on sig_read_fd so the dispatch read handler drains without blocking. */
    int fl = fcntl(sig_read_fd, F_GETFL, 0);
    if (fl >= 0 && (fl & O_NONBLOCK) == 0) {
        (void)fcntl(sig_read_fd, F_SETFL, fl | O_NONBLOCK);
    }

    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        FcMacDaemonDelegate *del = [[FcMacDaemonDelegate alloc] initWithExecPath:exec_path
                                                                       sigReadFd:sig_read_fd];
        [app setDelegate:del];
        [del armSignalWatch];
        [app run];
        [del cleanupSources];
        [app setDelegate:nil];
    }
    return 0;
}
