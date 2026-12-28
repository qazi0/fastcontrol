#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <LocalAuthentication/LocalAuthentication.h>
#import <Security/Security.h>

#include "md_platform_internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *kLaunchAgentLabel = "com.fastcontrol";

static bool build_launchagent_plist_path(char *out, size_t cap) {
    const char *home = std::getenv("HOME");
    if (!home || home[0] == '\0') {
        return false;
    }
    int n = std::snprintf(out,
                          cap,
                          "%s/Library/LaunchAgents/%s.plist",
                          home,
                          kLaunchAgentLabel);
    return (n > 0 && (size_t)n < cap);
}

static bool ensure_dir_exists(const char *path, mode_t mode) {
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        return true;
    }
    return (mkdir(path, mode) == 0);
}

MdHostPermissions md_host_check_permissions(void) {
    MdHostPermissions perms;
    perms.screen_recording = CGPreflightScreenCaptureAccess();
    perms.accessibility = AXIsProcessTrusted() ? true : false;
    return perms;
}

void md_host_request_screen_permission(void) {
    (void)CGRequestScreenCaptureAccess();
    @autoreleasepool {
        NSURL *url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"];
        if (url != nil) {
            [[NSWorkspace sharedWorkspace] openURL:url];
        }
    }
}

void md_host_request_accessibility_permission(void) {
    @autoreleasepool {
        NSDictionary *opts = @{ (__bridge id)kAXTrustedCheckOptionPrompt : @YES };
        (void)AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts);
        NSURL *url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"];
        if (url != nil) {
            [[NSWorkspace sharedWorkspace] openURL:url];
        }
    }
}

bool md_host_is_launchagent_installed(void) {
    char plist_path[512];
    if (!build_launchagent_plist_path(plist_path, sizeof(plist_path))) {
        return false;
    }
    return (access(plist_path, F_OK) == 0);
}

enum MdLaunchAgentProbeState {
    MD_LA_LOADED = 0,
    MD_LA_NOT_LOADED = 1,
    MD_LA_PROBE_ERROR = 2
};

static MdLaunchAgentProbeState probe_launchagent_state(const char *service_target) {
    char *argv[] = {
        (char *)"/bin/launchctl",
        (char *)"print",
        (char *)service_target,
        NULL
    };
    char out[512];
    size_t len = 0u;
    int exit_code = -1;
    MdStatus st = md_macos_run_tool_bounded_merged("/bin/launchctl",
                                                   argv,
                                                   1500u,
                                                   out,
                                                   sizeof(out),
                                                   &len,
                                                   &exit_code);
    if (st != MD_OK || exit_code < 0) {
        return MD_LA_PROBE_ERROR;
    }
    if (exit_code == 0) {
        return MD_LA_LOADED;
    }
    if (exit_code == 113 || std::strstr(out, "Could not find service") != NULL) {
        return MD_LA_NOT_LOADED;
    }
    return MD_LA_PROBE_ERROR;
}

MdStatus md_macos_set_launchagent_enabled_opts(bool enabled,
                                               const char *app_exec_path,
                                               bool bootstrap_now) {
    char plist_path[512];
    if (!build_launchagent_plist_path(plist_path, sizeof(plist_path))) {
        return MD_ERR_IO;
    }

    char domain[64];
    char service_target[128];
    std::snprintf(domain, sizeof(domain), "gui/%u", (unsigned int)getuid());
    std::snprintf(service_target, sizeof(service_target), "%s/%s", domain, kLaunchAgentLabel);

    if (!enabled) {
        const char *xpc_name = std::getenv("XPC_SERVICE_NAME");
        bool is_self_job = (xpc_name != NULL && std::strcmp(xpc_name, kLaunchAgentLabel) == 0);
        if (is_self_job) {
            if (access(plist_path, F_OK) == 0 && unlink(plist_path) != 0) {
                return MD_ERR_IO;
            }
            char *dis_argv[] = {
                (char *)"/bin/launchctl",
                (char *)"disable",
                service_target,
                NULL
            };
            char out[256];
            size_t len = 0u;
            int exit_code = -1;
            MdStatus dis_st = md_macos_run_tool_bounded_merged("/bin/launchctl",
                                                               dis_argv,
                                                               2000u,
                                                               out,
                                                               sizeof(out),
                                                               &len,
                                                               &exit_code);
            if (dis_st != MD_OK || exit_code != 0) {
                return MD_ERR_IO;
            }
            return MD_OK;
        }
        MdLaunchAgentProbeState cur = probe_launchagent_state(service_target);
        if (cur == MD_LA_PROBE_ERROR) {
            return MD_ERR_IO;
        }
        if (cur == MD_LA_LOADED) {
            char *argv[] = {
                (char *)"/bin/launchctl",
                (char *)"bootout",
                service_target,
                NULL
            };
            char out[256];
            size_t len = 0u;
            int exit_code = -1;
            MdStatus st = md_macos_run_tool_bounded_merged("/bin/launchctl",
                                                           argv,
                                                           2000u,
                                                           out,
                                                           sizeof(out),
                                                           &len,
                                                           &exit_code);
            if (st != MD_OK || exit_code != 0) {
                if (probe_launchagent_state(service_target) != MD_LA_NOT_LOADED) {
                    return MD_ERR_IO;
                }
            }
        }
        if (access(plist_path, F_OK) == 0 && unlink(plist_path) != 0) {
            return MD_ERR_IO;
        }
        return MD_OK;
    }

    if (!app_exec_path || app_exec_path[0] == '\0') {
        return MD_ERR_INVALID_ARG;
    }

    const char *home = std::getenv("HOME");
    if (!home || home[0] == '\0') {
        return MD_ERR_IO;
    }

    char lib_dir[512];
    char agents_dir[512];
    char logs_root[512];
    char logs_dir[512];
    std::snprintf(lib_dir, sizeof(lib_dir), "%s/Library", home);
    std::snprintf(agents_dir, sizeof(agents_dir), "%s/Library/LaunchAgents", home);
    std::snprintf(logs_root, sizeof(logs_root), "%s/Library/Logs", home);
    std::snprintf(logs_dir, sizeof(logs_dir), "%s/Library/Logs/FastControl", home);
    (void)ensure_dir_exists(lib_dir, 0755);
    (void)ensure_dir_exists(agents_dir, 0755);
    (void)ensure_dir_exists(logs_root, 0755);
    (void)ensure_dir_exists(logs_dir, 0700);

    @autoreleasepool {
        NSString *exec_ns = [NSString stringWithUTF8String:app_exec_path];
        NSString *out_log = [NSString stringWithFormat:@"%s/host.out.log", logs_dir];
        NSString *err_log = [NSString stringWithFormat:@"%s/host.err.log", logs_dir];
        NSDictionary *plist = @{
            @"Label" : [NSString stringWithUTF8String:kLaunchAgentLabel],
            @"ProgramArguments" : @[ exec_ns, @"-no-qr" ],
            @"RunAtLoad" : @YES,
            @"KeepAlive" : @{ @"SuccessfulExit" : @NO },
            @"ProcessType" : @"Interactive",
            @"StandardOutPath" : out_log,
            @"StandardErrorPath" : err_log
        };
        NSError *ser_err = nil;
        NSData *xml = [NSPropertyListSerialization dataWithPropertyList:plist
                                                                 format:NSPropertyListXMLFormat_v1_0
                                                                options:0
                                                                  error:&ser_err];
        if (!xml || ser_err != nil) {
            return MD_ERR_IO;
        }

        char tmp_path[560];
        std::snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", plist_path);
        int fd = mkstemp(tmp_path);
        if (fd < 0) {
            return MD_ERR_IO;
        }
        (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
        (void)fchmod(fd, 0644);
        const uint8_t *bytes = (const uint8_t *)xml.bytes;
        size_t rem = xml.length;
        bool write_ok = true;
        while (rem > 0u) {
            ssize_t w = write(fd, bytes, rem);
            if (w <= 0) {
                write_ok = false;
                break;
            }
            bytes += (size_t)w;
            rem -= (size_t)w;
        }
        if (write_ok && fsync(fd) != 0) {
            write_ok = false;
        }
        close(fd);
        if (!write_ok || rename(tmp_path, plist_path) != 0) {
            unlink(tmp_path);
            return MD_ERR_IO;
        }
    }

    {
        char *en_argv[] = {
            (char *)"/bin/launchctl",
            (char *)"enable",
            service_target,
            NULL
        };
        char en_out[256];
        size_t en_len = 0u;
        int en_rc = -1;
        MdStatus en_st = md_macos_run_tool_bounded_merged("/bin/launchctl",
                                                          en_argv,
                                                          2000u,
                                                          en_out,
                                                          sizeof(en_out),
                                                          &en_len,
                                                          &en_rc);
        if (en_st != MD_OK || en_rc != 0) {
            return MD_ERR_IO;
        }
    }

    if (bootstrap_now) {
        MdLaunchAgentProbeState cur = probe_launchagent_state(service_target);
        if (cur == MD_LA_PROBE_ERROR) {
            return MD_ERR_IO;
        }
        if (cur == MD_LA_LOADED) {
            char *bootout_argv[] = {
                (char *)"/bin/launchctl",
                (char *)"bootout",
                service_target,
                NULL
            };
            char out[256];
            size_t len = 0u;
            int exit_code = -1;
            MdStatus bo_st = md_macos_run_tool_bounded_merged("/bin/launchctl",
                                                              bootout_argv,
                                                              2000u,
                                                              out,
                                                              sizeof(out),
                                                              &len,
                                                              &exit_code);
            if (bo_st != MD_OK || exit_code != 0) {
                if (probe_launchagent_state(service_target) != MD_LA_NOT_LOADED) {
                    return MD_ERR_IO;
                }
            }
        }
        char *boot_argv[] = {
            (char *)"/bin/launchctl",
            (char *)"bootstrap",
            domain,
            plist_path,
            NULL
        };
        char out[256];
        size_t len = 0u;
        int exit_code = -1;
        MdStatus st = md_macos_run_tool_bounded_merged("/bin/launchctl",
                                                       boot_argv,
                                                       2000u,
                                                       out,
                                                       sizeof(out),
                                                       &len,
                                                       &exit_code);
        if (st != MD_OK || exit_code != 0) {
            return MD_ERR_IO;
        }
    }

    return MD_OK;
}

MdStatus md_host_set_launchagent_enabled(bool enabled, const char *app_exec_path) {
    return md_macos_set_launchagent_enabled_opts(enabled, app_exec_path, true);
}

static OSStatus keychain_read_seeds(uint8_t x25519_sk[MD_KEY_LEN],
                                    uint8_t ed25519_seed[MD_ED25519_SEED_LEN]) {
    @autoreleasepool {
        LAContext *la_ctx = [[LAContext alloc] init];
        la_ctx.interactionNotAllowed = YES;
        NSDictionary *query = @{
            (__bridge id)kSecClass : (__bridge id)kSecClassGenericPassword,
            (__bridge id)kSecAttrService : @"com.fastcontrol.screen.identity",
            (__bridge id)kSecAttrAccount : @"host-v1",
            (__bridge id)kSecReturnData : @YES,
            (__bridge id)kSecMatchLimit : (__bridge id)kSecMatchLimitOne,
            (__bridge id)kSecUseDataProtectionKeychain : @YES,
            (__bridge id)kSecUseAuthenticationContext : la_ctx
        };
        CFTypeRef result = NULL;
        OSStatus status = SecItemCopyMatching((__bridge CFDictionaryRef)query, &result);
        if (status != errSecSuccess) {
            return status;
        }
        if (!result) {
            return errSecDecode;
        }
        NSData *data = CFBridgingRelease(result);
        if (![data isKindOfClass:[NSData class]] ||
            data.length != (MD_KEY_LEN + MD_ED25519_SEED_LEN)) {
            return errSecDecode;
        }
        const uint8_t *raw = (const uint8_t *)data.bytes;
        std::memcpy(x25519_sk, raw, MD_KEY_LEN);
        std::memcpy(ed25519_seed, raw + MD_KEY_LEN, MD_ED25519_SEED_LEN);
        return errSecSuccess;
    }
}

static OSStatus keychain_save_seeds(const uint8_t x25519_sk[MD_KEY_LEN],
                                    const uint8_t ed25519_seed[MD_ED25519_SEED_LEN]) {
    @autoreleasepool {
        uint8_t combined[MD_KEY_LEN + MD_ED25519_SEED_LEN];
        std::memcpy(combined, x25519_sk, MD_KEY_LEN);
        std::memcpy(combined + MD_KEY_LEN, ed25519_seed, MD_ED25519_SEED_LEN);
        NSData *data = [NSData dataWithBytes:combined length:sizeof(combined)];
        md_secure_wipe(combined, sizeof(combined));

        LAContext *la_ctx = [[LAContext alloc] init];
        la_ctx.interactionNotAllowed = YES;
        NSDictionary *query = @{
            (__bridge id)kSecClass : (__bridge id)kSecClassGenericPassword,
            (__bridge id)kSecAttrService : @"com.fastcontrol.screen.identity",
            (__bridge id)kSecAttrAccount : @"host-v1",
            (__bridge id)kSecUseDataProtectionKeychain : @YES,
            (__bridge id)kSecUseAuthenticationContext : la_ctx
        };
        NSDictionary *attrs = @{
            (__bridge id)kSecValueData : data,
            (__bridge id)kSecAttrAccessible : (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
        };
        OSStatus upd = SecItemUpdate((__bridge CFDictionaryRef)query, (__bridge CFDictionaryRef)attrs);
        if (upd == errSecItemNotFound) {
            NSMutableDictionary *add_dict = [query mutableCopy];
            [add_dict addEntriesFromDictionary:attrs];
            return SecItemAdd((__bridge CFDictionaryRef)add_dict, NULL);
        }
        return upd;
    }
}

MdStatus md_macos_load_or_create_identity(const char *data_dir,
                                          bool allow_keychain,
                                          MdIdentity *out_id) {
    if (!data_dir || !out_id) {
        return MD_ERR_INVALID_ARG;
    }

    @autoreleasepool {
        const char *env_kc = std::getenv("FASTCONTROL_USE_KEYCHAIN");
        bool use_dp_keychain = allow_keychain && env_kc != NULL && std::strcmp(env_kc, "1") == 0;

        if (use_dp_keychain) {
            uint8_t x_sk[MD_KEY_LEN];
            uint8_t ed_seed[MD_ED25519_SEED_LEN];
            OSStatus kc_st = keychain_read_seeds(x_sk, ed_seed);
            if (kc_st == errSecSuccess) {
                MdStatus st = md_identity_from_seeds(x_sk, ed_seed, out_id);
                md_secure_wipe(x_sk, sizeof(x_sk));
                md_secure_wipe(ed_seed, sizeof(ed_seed));
                return st;
            }
            md_secure_wipe(x_sk, sizeof(x_sk));
            md_secure_wipe(ed_seed, sizeof(ed_seed));
            if (kc_st != errSecItemNotFound) {
                return MD_ERR_IO;
            }
        }

        char id_path[512];
        int n = std::snprintf(id_path, sizeof(id_path), "%s/screen_identity.bin", data_dir);
        if (n <= 0 || (size_t)n >= sizeof(id_path)) {
            return MD_ERR_INVALID_ARG;
        }

        /* One-time non-destructive migration from legacy MachDesk host_identity.bin when in ~/.fastcontrol. */
        if (access(id_path, F_OK) != 0) {
            const char *home = std::getenv("HOME");
            if (home && home[0] != '\0') {
                char default_fc_dir[512];
                std::snprintf(default_fc_dir, sizeof(default_fc_dir), "%s/.fastcontrol", home);
                if (std::strcmp(data_dir, default_fc_dir) == 0) {
                    char legacy_path[512];
                    std::snprintf(legacy_path, sizeof(legacy_path),
                                  "%s/Library/Application Support/MachDesk/host_identity.bin", home);
                    if (access(legacy_path, R_OK) == 0) {
                        MdIdentity migrated;
                        if (md_identity_load_or_create(legacy_path, &migrated) == MD_OK) {
                            (void)md_identity_save(id_path, &migrated);
                            md_identity_wipe(&migrated);
                        }
                    }
                }
            }
        }

        MdStatus st = md_identity_load_or_create(id_path, out_id);
        if (st == MD_ERR_PROTOCOL) {
            /* Auto-heal raw 64-byte seed file written by an earlier migration build into MDID1 format. */
            struct stat id_st;
            if (lstat(id_path, &id_st) == 0 && S_ISREG(id_st.st_mode) &&
                (size_t)id_st.st_size == (MD_KEY_LEN + MD_ED25519_SEED_LEN)) {
                int rfd = open(id_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
                if (rfd >= 0) {
                    uint8_t raw[MD_KEY_LEN + MD_ED25519_SEED_LEN];
                    size_t got = 0u;
                    while (got < sizeof(raw)) {
                        ssize_t nr = read(rfd, raw + got, sizeof(raw) - got);
                        if (nr < 0) {
                            if (errno == EINTR) continue;
                            break;
                        }
                        if (nr == 0) break;
                        got += (size_t)nr;
                    }
                    close(rfd);
                    if (got == sizeof(raw)) {
                        MdIdentity healed;
                        if (md_identity_from_seeds(raw, raw + MD_KEY_LEN, &healed) == MD_OK) {
                            if (md_identity_save(id_path, &healed) == MD_OK) {
                                *out_id = healed;
                                st = MD_OK;
                            }
                            md_identity_wipe(&healed);
                        }
                    }
                    md_secure_wipe(raw, sizeof(raw));
                }
            }
        }
        if (st == MD_OK && use_dp_keychain) {
            if (keychain_save_seeds(out_id->x25519_sk, out_id->ed25519_seed) != errSecSuccess) {
                return MD_ERR_IO;
            }
        }
        return st;
    }
}
