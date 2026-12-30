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
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <dns_sd.h>
#elif defined(_WIN32)
#include <iphlpapi.h>
#include <wctype.h>
#endif

#ifndef _WIN32
extern char **environ;
#endif

static pthread_mutex_t g_mdns_mu = PTHREAD_MUTEX_INITIALIZER;
#ifdef __APPLE__
static DNSServiceRef g_mdns_ref = NULL;
#elif !defined(_WIN32)
static pid_t g_mdns_pid = -1;
#endif
#ifndef _WIN32
static bool g_mdns_atexit_registered = false;
#endif

static bool is_cgnat_u32(uint32_t ip_host) {
    /* 100.64.0.0/10 (Tailscale CGNAT range) */
    return (ip_host & 0xFFC00000u) == 0x64400000u;
}

static bool is_private_u32(uint32_t ip_host) {
    if ((ip_host & 0xFF000000u) == 0x0A000000u) {
        return true; /* 10.0.0.0/8 */
    }
    if ((ip_host & 0xFFF00000u) == 0xAC100000u) {
        return true; /* 172.16.0.0/12 */
    }
    if ((ip_host & 0xFFFF0000u) == 0xC0A80000u) {
        return true; /* 192.168.0.0/16 */
    }
    return false;
}

#ifndef _WIN32
static bool has_prefix_ci(const char *s, const char *prefix) {
    if (!s || !prefix) {
        return false;
    }
    while (*prefix != '\0') {
        if (*s == '\0') {
            return false;
        }
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) {
            return false;
        }
        s++;
        prefix++;
    }
    return true;
}

static bool is_physical_lan_iface(const char *name) {
    if (!name || name[0] == '\0') {
        return false;
    }
    return has_prefix_ci(name, "en") || has_prefix_ci(name, "eth") || has_prefix_ci(name, "wl");
}
#else
static bool win_wstr_contains_ci(const WCHAR *hay, const char *needle) {
    if (!hay || !needle || needle[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const WCHAR *p = hay; *p != L'\0'; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != L'\0' &&
               towlower((wint_t)p[i]) == (wint_t)tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

static bool win_is_virtual_lan_adapter(const IP_ADAPTER_ADDRESSES *aa) {
    static const char *const kVirt[] = {
        "vmware", "virtualbox", "vethernet", "hyper-v",
        "wsl", "docker", "loopback", "npcap", "bluetooth", "teredo", "isatap"
    };
    for (size_t i = 0; i < sizeof(kVirt) / sizeof(kVirt[0]); i++) {
        if (win_wstr_contains_ci(aa->Description, kVirt[i]) ||
            win_wstr_contains_ci(aa->FriendlyName, kVirt[i])) {
            return true;
        }
    }
    return false;
}

static bool is_apipa_u32(uint32_t ip_host) {
    /* 169.254.0.0/16 link-local APIPA */
    return (ip_host & 0xFFFF0000u) == 0xA9FE0000u;
}
#endif

bool net_is_loopback_ip(const char *ip) {
    if (!ip || ip[0] == '\0') {
        return false;
    }
    if (strcasecmp(ip, "localhost") == 0) {
        return true;
    }
    struct in_addr v4;
    if (inet_pton(AF_INET, ip, &v4) == 1) {
        uint32_t ip_host = ntohl(v4.s_addr);
        return (ip_host & 0xFF000000u) == 0x7F000000u;
    }
    struct in6_addr v6;
    if (inet_pton(AF_INET6, ip, &v6) == 1) {
        return IN6_IS_ADDR_LOOPBACK(&v6) != 0;
    }
    return false;
}

bool net_is_private_ipv4(const char *ip) {
    if (!ip || ip[0] == '\0') {
        return false;
    }
    struct in_addr v4;
    if (inet_pton(AF_INET, ip, &v4) != 1) {
        return false;
    }
    return is_private_u32(ntohl(v4.s_addr));
}

size_t net_discover_addrs(char out_ips[][64], size_t max_ips, char *out_preferred, size_t pref_cap) {
    size_t count = 0;
    char preferred[64];
    preferred[0] = '\0';

    if (out_ips && max_ips > 0) {
        snprintf(out_ips[count], 64, "127.0.0.1");
        count++;
    }

#ifdef _WIN32
    ULONG buf_len = 16384u;
    IP_ADAPTER_ADDRESSES *addrs = NULL;
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG ret = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3; attempt++) {
        free(addrs);
        addrs = (IP_ADAPTER_ADDRESSES *)malloc(buf_len);
        if (!addrs) {
            ret = ERROR_OUTOFMEMORY;
            break;
        }
        ret = GetAdaptersAddresses(AF_INET, flags, NULL, addrs, &buf_len);
        if (ret != ERROR_BUFFER_OVERFLOW) {
            break;
        }
    }
    if (ret == NO_ERROR && addrs != NULL) {
        for (const IP_ADAPTER_ADDRESSES *aa = addrs; aa != NULL; aa = aa->Next) {
            if (aa->OperStatus != IfOperStatusUp) {
                continue;
            }
            if (aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
                continue;
            }
            bool phys_type = (aa->IfType == IF_TYPE_ETHERNET_CSMACD ||
                              aa->IfType == IF_TYPE_IEEE80211);
            bool virt_adapter = win_is_virtual_lan_adapter(aa);
            for (const IP_ADAPTER_UNICAST_ADDRESS *ua = aa->FirstUnicastAddress;
                 ua != NULL;
                 ua = ua->Next) {
                if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) {
                    continue;
                }
                const struct sockaddr_in *sin_addr_p =
                    (const struct sockaddr_in *)ua->Address.lpSockaddr;
                uint32_t ip_host = ntohl(sin_addr_p->sin_addr.s_addr);
                if ((ip_host & 0xFF000000u) == 0x7F000000u || is_apipa_u32(ip_host)) {
                    continue;
                }
                bool cgnat = is_cgnat_u32(ip_host);
                bool lan_priv = phys_type && !virt_adapter && is_private_u32(ip_host);
                if (!cgnat && !lan_priv) {
                    continue;
                }
                char ip_str[INET_ADDRSTRLEN];
                if (!inet_ntop(AF_INET, &sin_addr_p->sin_addr, ip_str, sizeof(ip_str))) {
                    continue;
                }
                bool dup = false;
                if (out_ips) {
                    for (size_t i = 0; i < count; i++) {
                        if (strcmp(out_ips[i], ip_str) == 0) {
                            dup = true;
                            break;
                        }
                    }
                }
                if (!dup && out_ips && count < max_ips) {
                    snprintf(out_ips[count], 64, "%s", ip_str);
                    count++;
                }
                if (preferred[0] == '\0' || cgnat) {
                    snprintf(preferred, sizeof(preferred), "%s", ip_str);
                }
            }
        }
    }
    free(addrs);
#else
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) == 0 && ifap != NULL) {
        for (struct ifaddrs *ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || !ifa->ifa_name) {
                continue;
            }
            if ((ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_LOOPBACK) != 0) {
                continue;
            }
            if (ifa->ifa_addr->sa_family != AF_INET) {
                continue;
            }
            const struct sockaddr_in *sin_addr_p = (const struct sockaddr_in *)ifa->ifa_addr;
            uint32_t ip_host = ntohl(sin_addr_p->sin_addr.s_addr);
            bool cgnat = is_cgnat_u32(ip_host);
            bool lan_priv = is_physical_lan_iface(ifa->ifa_name) && is_private_u32(ip_host);
            if (!cgnat && !lan_priv) {
                continue;
            }
            char ip_str[INET_ADDRSTRLEN];
            if (!inet_ntop(AF_INET, &sin_addr_p->sin_addr, ip_str, sizeof(ip_str))) {
                continue;
            }
            bool dup = false;
            if (out_ips) {
                for (size_t i = 0; i < count; i++) {
                    if (strcmp(out_ips[i], ip_str) == 0) {
                        dup = true;
                        break;
                    }
                }
            }
            if (!dup && out_ips && count < max_ips) {
                snprintf(out_ips[count], 64, "%s", ip_str);
                count++;
            }
            if (preferred[0] == '\0' || cgnat) {
                snprintf(preferred, sizeof(preferred), "%s", ip_str);
            }
        }
        freeifaddrs(ifap);
    }
#endif

    if (preferred[0] == '\0') {
        snprintf(preferred, sizeof(preferred), "127.0.0.1");
    }
    if (out_preferred && pref_cap > 0) {
        snprintf(out_preferred, pref_cap, "%s", preferred);
    }
    return count;
}

static void mdns_stop_locked(void) {
#ifdef __APPLE__
    if (g_mdns_ref != NULL) {
        DNSServiceRef ref = g_mdns_ref;
        g_mdns_ref = NULL;
        DNSServiceRefDeallocate(ref);
    }
#elif defined(_WIN32)
    /* Windows mDNS advertisement is a clean zero-resource no-op. */
#else
    if (g_mdns_pid <= 0) {
        return;
    }
    pid_t target = g_mdns_pid;
    g_mdns_pid = -1;

    (void)kill(target, SIGTERM);
    int wstatus = 0;
    for (int attempt = 0; attempt < 20; attempt++) {
        pid_t r = waitpid(target, &wstatus, WNOHANG);
        if (r == target || (r < 0 && errno == ECHILD)) {
            return;
        }
        struct timespec ts = {0, 10000000L}; /* 10 ms */
        nanosleep(&ts, NULL);
    }
    (void)kill(target, SIGKILL);
    while (waitpid(target, &wstatus, 0) < 0 && errno == EINTR) {
    }
#endif
}

void net_mdns_stop(void) {
    pthread_mutex_lock(&g_mdns_mu);
    mdns_stop_locked();
    pthread_mutex_unlock(&g_mdns_mu);
}

#ifndef _WIN32
static void mdns_atexit_cleanup(void) {
    net_mdns_stop();
}
#endif

void net_mdns_start_ex(
    const char *host_name,
    int port,
    bool use_tls,
    const char *token_fp,
    const char *local_host,
    bool has_screen,
    bool has_voice,
    uint16_t udp_port
) {
    if (port <= 0 || port > 65535) {
        return;
    }

    char svc_name[128];
    if (host_name && host_name[0] != '\0') {
        snprintf(svc_name, sizeof(svc_name), "%s", host_name);
    } else {
        snprintf(svc_name, sizeof(svc_name), "fastcontrol");
    }

    char short_host[144];
    short_host[0] = '\0';
    if (local_host && local_host[0] != '\0') {
        snprintf(short_host, sizeof(short_host), "%s", local_host);
        size_t slen = strlen(short_host);
        while (slen > 0u && short_host[slen - 1u] == '.') {
            short_host[--slen] = '\0';
        }
        if (slen > 6u && strcasecmp(short_host + slen - 6u, ".local") == 0) {
            short_host[slen - 6u] = '\0';
        }
    }

#ifdef __APPLE__
    pthread_mutex_lock(&g_mdns_mu);
    mdns_stop_locked();

    uint8_t txt_buf[512];
    TXTRecordRef txt;
    TXTRecordCreate(&txt, (uint16_t)sizeof(txt_buf), txt_buf);

    if (token_fp && token_fp[0] != '\0') {
        char fp12[13];
        snprintf(fp12, sizeof(fp12), "%.12s", token_fp);
        (void)TXTRecordSetValue(&txt, "fp", (uint8_t)strlen(fp12), fp12);
    }
    if (short_host[0] != '\0') {
        size_t hlen = strlen(short_host);
        if (hlen > 250u) {
            hlen = 250u;
        }
        (void)TXTRecordSetValue(&txt, "host", (uint8_t)hlen, short_host);
    }
    const char *tls_val = use_tls ? "1" : "0";
    const char *screen_val = has_screen ? "1" : "0";
    const char *voice_val = has_voice ? "1" : "0";
    (void)TXTRecordSetValue(&txt, "tls", 1u, tls_val);
    (void)TXTRecordSetValue(&txt, "v", 1u, "3");
    (void)TXTRecordSetValue(&txt, "agents", 1u, "1");
    (void)TXTRecordSetValue(&txt, "screen", 1u, screen_val);
    (void)TXTRecordSetValue(&txt, "voice", 1u, voice_val);
    (void)TXTRecordSetValue(&txt, "platform", 6u, "darwin");
    if (has_screen && udp_port > 0u) {
        char udp_val[16];
        snprintf(udp_val, sizeof(udp_val), "%u", (unsigned int)udp_port);
        (void)TXTRecordSetValue(&txt, "udp_port", (uint8_t)strlen(udp_val), udp_val);
    }

    DNSServiceRef ref = NULL;
    DNSServiceErrorType err = DNSServiceRegister(
        &ref,
        0,
        0,
        svc_name,
        "_fastcontrol._tcp",
        "local",
        NULL,
        htons((uint16_t)port),
        TXTRecordGetLength(&txt),
        TXTRecordGetBytesPtr(&txt),
        NULL,
        NULL
    );
    TXTRecordDeallocate(&txt);

    if (err == kDNSServiceErr_NoError && ref != NULL) {
        g_mdns_ref = ref;
        if (!g_mdns_atexit_registered) {
            g_mdns_atexit_registered = true;
            atexit(mdns_atexit_cleanup);
        }
    }
    pthread_mutex_unlock(&g_mdns_mu);
#elif defined(_WIN32)
    (void)svc_name;
    (void)short_host;
    (void)use_tls;
    (void)token_fp;
    (void)has_screen;
    (void)has_voice;
    (void)udp_port;
#else
    if (access("/usr/bin/dns-sd", X_OK) != 0) {
        return;
    }

    pthread_mutex_lock(&g_mdns_mu);
    mdns_stop_locked();

    char port_buf[16];
    snprintf(port_buf, sizeof(port_buf), "%d", port);

    char arg_bin[] = "/usr/bin/dns-sd";
    char arg_flag[] = "-R";
    char arg_type[] = "_fastcontrol._tcp";
    char arg_domain[] = "local";
    char arg_ver[] = "v=3";
    char arg_tls_on[] = "tls=1";
    char arg_tls_off[] = "tls=0";
    char arg_agents[] = "agents=1";
    char arg_screen_on[] = "screen=1";
    char arg_screen_off[] = "screen=0";
    char arg_voice_on[] = "voice=1";
    char arg_voice_off[] = "voice=0";
    char arg_platform[] = "platform=linux";
    char arg_udp[32];
    char arg_fp[32];
    char arg_host[160];
    arg_udp[0] = '\0';
    arg_fp[0] = '\0';
    arg_host[0] = '\0';

    if (has_screen && udp_port > 0u) {
        snprintf(arg_udp, sizeof(arg_udp), "udp_port=%u", (unsigned int)udp_port);
    }
    if (token_fp && token_fp[0] != '\0') {
        snprintf(arg_fp, sizeof(arg_fp), "fp=%.12s", token_fp);
    }
    if (short_host[0] != '\0') {
        snprintf(arg_host, sizeof(arg_host), "host=%s", short_host);
    }

    char *argv[18];
    size_t argc = 0u;
    argv[argc++] = arg_bin;
    argv[argc++] = arg_flag;
    argv[argc++] = svc_name;
    argv[argc++] = arg_type;
    argv[argc++] = arg_domain;
    argv[argc++] = port_buf;
    if (arg_fp[0] != '\0') {
        argv[argc++] = arg_fp;
    }
    if (arg_host[0] != '\0') {
        argv[argc++] = arg_host;
    }
    argv[argc++] = use_tls ? arg_tls_on : arg_tls_off;
    argv[argc++] = arg_ver;
    argv[argc++] = arg_agents;
    argv[argc++] = has_screen ? arg_screen_on : arg_screen_off;
    argv[argc++] = has_voice ? arg_voice_on : arg_voice_off;
    argv[argc++] = arg_platform;
    if (arg_udp[0] != '\0') {
        argv[argc++] = arg_udp;
    }
    argv[argc] = NULL;

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        pthread_mutex_unlock(&g_mdns_mu);
        return;
    }
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        pthread_mutex_unlock(&g_mdns_mu);
        return;
    }

    (void)posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    (void)posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    (void)posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    short flags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    (void)posix_spawnattr_setflags(&attr, flags);
    (void)posix_spawnattr_setpgroup(&attr, 0);

    pid_t child = -1;
    int rc = posix_spawn(&child, "/usr/bin/dns-sd", &actions, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);

    if (rc == 0 && child > 0) {
        g_mdns_pid = child;
        if (!g_mdns_atexit_registered) {
            g_mdns_atexit_registered = true;
            atexit(mdns_atexit_cleanup);
        }
    }
    pthread_mutex_unlock(&g_mdns_mu);
#endif
}

void net_mdns_start(
    const char *host_name,
    int port,
    bool use_tls,
    const char *token_fp,
    const char *local_host
) {
    net_mdns_start_ex(host_name, port, use_tls, token_fp, local_host, false, false, 0u);
}

size_t net_get_host_endpoints(uint16_t port, NetHostEndpoint *out, size_t max_out) {
    if (!out || max_out == 0u || port == 0u) {
        return 0u;
    }
    char ips[32][64];
    size_t ip_count = net_discover_addrs(ips, 32u, NULL, 0u);
    size_t count = 0u;

    /* 1. RFC 1918 LAN IPv4 addresses first */
    for (size_t i = 0u; i < ip_count && count < max_out; i++) {
        if (net_is_loopback_ip(ips[i])) {
            continue;
        }
        if (net_is_private_ipv4(ips[i])) {
            (void)snprintf(out[count].host, sizeof(out[count].host), "%s", ips[i]);
            out[count].port = port;
            (void)snprintf(out[count].kind, sizeof(out[count].kind), "lan");
            count++;
        }
    }

    /* 2. Bonjour .local hostname */
    char local_host[256] = "";
    if (count < max_out && net_local_hostname(local_host, sizeof(local_host))) {
        (void)snprintf(out[count].host, sizeof(out[count].host), "%s", local_host);
        out[count].port = port;
        (void)snprintf(out[count].kind, sizeof(out[count].kind), "lan");
        count++;
    }

    /* 3. Tailscale CGNAT 100.64.0.0/10 IPv4 addresses */
    for (size_t i = 0u; i < ip_count && count < max_out; i++) {
        if (net_is_loopback_ip(ips[i]) || net_is_private_ipv4(ips[i])) {
            continue;
        }
        struct in_addr v4;
        if (inet_pton(AF_INET, ips[i], &v4) == 1 && is_cgnat_u32(ntohl(v4.s_addr))) {
            (void)snprintf(out[count].host, sizeof(out[count].host), "%s", ips[i]);
            out[count].port = port;
            (void)snprintf(out[count].kind, sizeof(out[count].kind), "tailscale");
            count++;
        }
    }

    /* 4. Tailscale MagicDNS .ts.net hostname */
    char ts_host[256] = "";
    if (count < max_out && net_tailscale_hostname(ts_host, sizeof(ts_host))) {
        (void)snprintf(out[count].host, sizeof(out[count].host), "%s", ts_host);
        out[count].port = port;
        (void)snprintf(out[count].kind, sizeof(out[count].kind), "tailscale");
        count++;
    }

    return count;
}

bool net_local_hostname(char *out, size_t cap) {
    if (!out || cap < 8u) {
        return false;
    }
    out[0] = '\0';
    char raw[128] = "";
#ifdef __APPLE__
    CFStringRef cf = SCDynamicStoreCopyLocalHostName(NULL);
    if (cf) {
        (void)CFStringGetCString(cf, raw, (CFIndex)sizeof(raw), kCFStringEncodingUTF8);
        CFRelease(cf);
    }
#elif defined(_WIN32)
    DWORD comp_len = (DWORD)(sizeof(raw) - 1u);
    if (!GetComputerNameExA(ComputerNameDnsHostname, raw, &comp_len)) {
        raw[0] = '\0';
    } else {
        raw[comp_len] = '\0';
    }
#endif
    if (raw[0] == '\0') {
        if (gethostname(raw, sizeof(raw) - 1u) != 0) {
            return false;
        }
        raw[sizeof(raw) - 1u] = '\0';
    }
    struct in_addr a4;
    struct in6_addr a6;
    if (inet_pton(AF_INET, raw, &a4) == 1 || inet_pton(AF_INET6, raw, &a6) == 1) {
        return false;
    }
    char lower[144];
    size_t hl = 0u;
    for (const unsigned char *p = (const unsigned char *)raw; *p && hl + 1u < sizeof(lower); p++) {
        lower[hl++] = (char)tolower(*p);
    }
    lower[hl] = '\0';
    while (hl > 0u && lower[hl - 1u] == '.') {
        lower[--hl] = '\0';
    }
    if (hl == 0u) {
        return false;
    }
    bool has_local = (hl >= 6u && strcmp(lower + hl - 6u, ".local") == 0);
    int n = snprintf(out, cap, "%s%s", lower, has_local ? "" : ".local");
    return (n > 0 && (size_t)n < cap);
}

static bool ends_with_ci(const char *s, const char *suffix) {
    if (!s || !suffix) {
        return false;
    }
    size_t slen = strlen(s);
    size_t suflen = strlen(suffix);
    if (slen < suflen) {
        return false;
    }
    return strcasecmp(s + slen - suflen, suffix) == 0;
}

static bool extract_url_host(const char *url, char *out, size_t cap) {
    if (!url || !out || cap == 0u) {
        return false;
    }
    out[0] = '\0';
    const char *rest = url;
    if (strncasecmp(url, "https://", 8) == 0) {
        rest = url + 8;
    } else if (strncasecmp(url, "http://", 7) == 0) {
        rest = url + 7;
    }
    const char *slash = strchr(rest, '/');
    size_t auth_len = slash ? (size_t)(slash - rest) : strlen(rest);
    if (auth_len == 0u) {
        return false;
    }
    if (rest[0] == '[') {
        const char *rb = (const char *)memchr(rest, ']', auth_len);
        if (!rb || rb <= rest + 1) {
            return false;
        }
        size_t hlen = (size_t)(rb - (rest + 1));
        if (hlen >= cap) {
            hlen = cap - 1u;
        }
        memcpy(out, rest + 1, hlen);
        out[hlen] = '\0';
        return true;
    }
    const char *colon = (const char *)memchr(rest, ':', auth_len);
    size_t hlen = colon ? (size_t)(colon - rest) : auth_len;
    if (hlen == 0u) {
        return false;
    }
    if (hlen >= cap) {
        hlen = cap - 1u;
    }
    memcpy(out, rest, hlen);
    out[hlen] = '\0';
    return true;
}

static int url_priority_rank(const char *url) {
    char host[256];
    if (!extract_url_host(url, host, sizeof(host))) {
        return 5;
    }
    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        uint32_t ip_host = ntohl(v4.s_addr);
        if (is_private_u32(ip_host)) {
            return 1; /* RFC 1918 private IPv4 */
        }
        if (is_cgnat_u32(ip_host)) {
            return 3; /* Tailscale 100.64/10 CGNAT IPv4 */
        }
        return 5;
    }
    if (ends_with_ci(host, ".local")) {
        return 2; /* Bonjour .local hostname */
    }
    if (ends_with_ci(host, ".ts.net")) {
        return 4; /* Tailscale MagicDNS .ts.net hostname */
    }
    return 5;
}

int net_compare_url_priority(const void *a, const void *b) {
    const char *ua = (const char *)a;
    const char *ub = (const char *)b;
    int ra = url_priority_rank(ua);
    int rb = url_priority_rank(ub);
    if (ra != rb) {
        return (ra < rb) ? -1 : 1;
    }
    return strcmp(ua, ub);
}

bool net_tailscale_hostname(char *out, size_t cap) {
    if (!out || cap < 8u) {
        return false;
    }
    out[0] = '\0';

#ifdef _WIN32
    static const char *const candidates[] = {
        "C:\\Program Files\\Tailscale\\tailscale.exe",
        "C:\\Program Files (x86)\\Tailscale\\tailscale.exe"
    };
    const char *ts_bin = NULL;
    for (size_t i = 0u; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (access(candidates[i], F_OK) == 0) {
            ts_bin = candidates[i];
            break;
        }
    }
#else
    static const char *const candidates[] = {
        "/Applications/Tailscale.app/Contents/MacOS/Tailscale",
        "/opt/homebrew/bin/tailscale",
        "/usr/local/bin/tailscale",
        "/usr/bin/tailscale"
    };
    const char *ts_bin = NULL;
    for (size_t i = 0u; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (access(candidates[i], X_OK) == 0) {
            ts_bin = candidates[i];
            break;
        }
    }
#endif
    if (!ts_bin) {
        return false;
    }

    int pipefd[2] = {-1, -1};
    if (pipe(pipefd) != 0) {
        return false;
    }
    (void)fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
    int rfl = fcntl(pipefd[0], F_GETFL, 0);
    if (rfl >= 0) {
        (void)fcntl(pipefd[0], F_SETFL, rfl | O_NONBLOCK);
    }

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }

    (void)posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    (void)posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    (void)posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    (void)posix_spawn_file_actions_addclose(&actions, pipefd[1]);
    (void)posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    short flags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    (void)posix_spawnattr_setflags(&attr, flags);
    (void)posix_spawnattr_setpgroup(&attr, 0);

    char bin_copy[256];
    snprintf(bin_copy, sizeof(bin_copy), "%s", ts_bin);
    char arg_status[] = "status";
    char arg_json[] = "--json";
    char *argv[] = {bin_copy, arg_status, arg_json, NULL};

    pid_t pid = -1;
    int rc = posix_spawn(&pid, ts_bin, &actions, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    close(pipefd[1]);

    if (rc != 0 || pid <= 0) {
        close(pipefd[0]);
        return false;
    }

    StrBuf json_buf;
    strbuf_init(&json_buf);
    uint64_t deadline = monotonic_ms() + 1000u;
    bool pipe_eof = false;
    bool child_exited = false;
    int wstatus = 0;

    for (;;) {
        uint64_t now = monotonic_ms();
        if (now >= deadline) {
            (void)kill(-pid, SIGTERM);
            struct timespec ts = {0, 20000000L};
            nanosleep(&ts, NULL);
            (void)kill(-pid, SIGKILL);
            while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {
            }
            close(pipefd[0]);
            strbuf_free(&json_buf);
            return false;
        }

        if (!pipe_eof) {
            int rem_ms = (int)(deadline - now);
            if (rem_ms > 50) {
                rem_ms = 50;
            }
            struct pollfd pfd;
            pfd.fd = pipefd[0];
            pfd.events = POLLIN;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, rem_ms);
            if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
                char tmp[4096];
                for (;;) {
                    ssize_t n = read(pipefd[0], tmp, sizeof(tmp));
                    if (n > 0) {
                        if (json_buf.len + (size_t)n <= 1024u * 1024u) {
                            (void)strbuf_append(&json_buf, tmp, (size_t)n);
                        }
                    } else if (n == 0) {
                        pipe_eof = true;
                        break;
                    } else {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            break;
                        }
                        if (errno == EINTR) {
                            continue;
                        }
                        pipe_eof = true;
                        break;
                    }
                }
            }
        } else if (!child_exited) {
            struct timespec ts = {0, 15000000L};
            nanosleep(&ts, NULL);
        }

        if (!child_exited) {
            pid_t wr = waitpid(pid, &wstatus, WNOHANG);
            if (wr == pid || (wr < 0 && errno == ECHILD)) {
                child_exited = true;
            }
        }

        if (child_exited && pipe_eof) {
            break;
        }
    }
    close(pipefd[0]);

    if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0 || !json_buf.data || json_buf.len == 0u) {
        strbuf_free(&json_buf);
        return false;
    }

    yyjson_doc *doc = yyjson_read(json_buf.data, json_buf.len, 0);
    strbuf_free(&json_buf);
    if (!doc) {
        return false;
    }

    bool ok = false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (yyjson_is_obj(root)) {
        yyjson_val *bs_val = yyjson_obj_get(root, "BackendState");
        const char *bs = yyjson_get_str(bs_val);
        if (!bs || strcmp(bs, "Running") == 0) {
            yyjson_val *self_val = yyjson_obj_get(root, "Self");
            if (yyjson_is_obj(self_val)) {
                const char *dns = yyjson_get_str(yyjson_obj_get(self_val, "DNSName"));
                if (dns && dns[0] != '\0') {
                    char lower[256];
                    size_t hl = 0u;
                    bool valid = true;
                    bool has_dot = false;
                    for (const unsigned char *p = (const unsigned char *)dns; *p != '\0'; p++) {
                        if (hl + 1u >= sizeof(lower)) {
                            valid = false;
                            break;
                        }
                        unsigned char ch = (unsigned char)tolower(*p);
                        if (!(isalnum(ch) || ch == '-' || ch == '.')) {
                            valid = false;
                            break;
                        }
                        lower[hl++] = (char)ch;
                    }
                    lower[hl] = '\0';
                    while (hl > 0u && lower[hl - 1u] == '.') {
                        lower[--hl] = '\0';
                    }
                    for (size_t i = 0u; i < hl; i++) {
                        if (lower[i] == '.') {
                            has_dot = true;
                            break;
                        }
                    }
                    struct in_addr a4;
                    struct in6_addr a6;
                    if (valid && hl > 0u && has_dot &&
                        inet_pton(AF_INET, lower, &a4) != 1 &&
                        inet_pton(AF_INET6, lower, &a6) != 1) {
                        int n = snprintf(out, cap, "%s", lower);
                        ok = (n > 0 && (size_t)n < cap);
                    }
                }
            }
        }
    }

    yyjson_doc_free(doc);
    return ok;
}
