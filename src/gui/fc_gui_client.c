/*
 * fastcontrol: Portable C17 SPKI-Pinned HTTP/1.1 Client And Zero-Config Discovery
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "screen/fc_gui.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#define FC_CLIENT_MAX_SERVERS_JSON_BYTES (256u * 1024u)
#define FC_CLIENT_MAX_TOKEN_BYTES        4096u
#define FC_CLIENT_MAX_HDR_BYTES          (64u * 1024u)
#define FC_CLIENT_MAX_RESP_BYTES         (32u * 1024u * 1024u)
#define FC_CLIENT_FAILOVER_CONNECT_MS    800u
#define FC_CLIENT_SINGLE_CONNECT_MS      2000u
#define FC_CLIENT_DEFAULT_TIMEOUT_MS     15000u
#define FC_CLIENT_URL_CACHE_CAP          16u

typedef struct FcParsedUrl {
    bool is_https;
    bool is_ipv6;
    char host[192];
    uint16_t port;
    char host_header[224];
} FcParsedUrl;

typedef struct FcWorkingUrlSlot {
    char key[256];
    char working_url[256];
    uint64_t updated_ms;
} FcWorkingUrlSlot;

static pthread_mutex_t g_url_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static FcWorkingUrlSlot g_url_cache[FC_CLIENT_URL_CACHE_CAP];

static void set_err(char *err_buf, size_t err_cap, const char *msg) {
    if (err_buf && err_cap > 0u) {
        (void)snprintf(err_buf, err_cap, "%s", msg ? msg : "");
    }
}

static void trim_ascii_inplace(char *s) {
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

static bool has_ctl_or_crlf(const char *s) {
    if (!s) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        if (*p < 0x20u || *p == 0x7fu) {
            return true;
        }
    }
    return false;
}

static bool normalize_pin_hex(const char *in, char out[65]) {
    if (!out) {
        return false;
    }
    out[0] = '\0';
    if (!in || in[0] == '\0') {
        return false;
    }
    size_t len = strlen(in);
    if (len != 64u) {
        return false;
    }
    for (size_t i = 0u; i < 64u; i++) {
        unsigned char c = (unsigned char)in[i];
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) {
            out[i] = (char)c;
        } else if (c >= 'A' && c <= 'F') {
            out[i] = (char)(c - 'A' + 'a');
        } else {
            out[0] = '\0';
            return false;
        }
    }
    out[64] = '\0';
    return true;
}

static bool copy_normalized_base_url(const char *raw, char out[256]) {
    if (!raw || !out) {
        return false;
    }
    char tmp[256];
    size_t raw_len = strlen(raw);
    if (raw_len == 0u || raw_len >= sizeof(tmp)) {
        return false;
    }
    memcpy(tmp, raw, raw_len + 1u);
    trim_ascii_inplace(tmp);
    size_t len = strlen(tmp);
    size_t scheme_len = 0u;
    if (strncasecmp(tmp, "https://", 8u) == 0) {
        memcpy(tmp, "https://", 8u);
        scheme_len = 8u;
    } else if (strncasecmp(tmp, "http://", 7u) == 0) {
        memcpy(tmp, "http://", 7u);
        scheme_len = 7u;
    } else {
        return false;
    }
    while (len > scheme_len && tmp[len - 1u] == '/') {
        tmp[--len] = '\0';
    }
    if (len <= scheme_len) {
        return false;
    }
    for (size_t i = scheme_len; i < len; i++) {
        unsigned char c = (unsigned char)tmp[i];
        if (c <= 0x20u || c == 0x7fu || c == '?' || c == '#' || c == '@' || c == '/') {
            return false;
        }
    }
    memcpy(out, tmp, len + 1u);
    return true;
}

static bool is_ip_literal(const char *host) {
    if (!host || host[0] == '\0') {
        return false;
    }
    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        return true;
    }
    struct in6_addr v6;
    if (inet_pton(AF_INET6, host, &v6) == 1) {
        return true;
    }
    return false;
}

static bool is_loopback_host(const char *host) {
    if (!host || host[0] == '\0') {
        return false;
    }
    if (strcasecmp(host, "localhost") == 0 || strcmp(host, "::1") == 0) {
        return true;
    }
    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        uint32_t ip = ntohl(v4.s_addr);
        return (ip & 0xff000000u) == 0x7f000000u;
    }
    return false;
}

static bool parse_base_url(const char *raw, FcParsedUrl *out) {
    if (!raw || !out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    char norm[256];
    if (!copy_normalized_base_url(raw, norm)) {
        return false;
    }

    const char *rest = NULL;
    if (strncmp(norm, "https://", 8u) == 0) {
        out->is_https = true;
        out->port = 443u;
        rest = norm + 8u;
    } else if (strncmp(norm, "http://", 7u) == 0) {
        out->is_https = false;
        out->port = 80u;
        rest = norm + 7u;
    } else {
        return false;
    }

    const char *port_str = NULL;
    if (rest[0] == '[') {
        const char *rb = strchr(rest, ']');
        if (!rb || rb == rest + 1) {
            return false;
        }
        size_t hlen = (size_t)(rb - (rest + 1));
        if (hlen == 0u || hlen >= sizeof(out->host)) {
            return false;
        }
        memcpy(out->host, rest + 1, hlen);
        out->host[hlen] = '\0';
        out->is_ipv6 = true;
        if (rb[1] == ':') {
            port_str = rb + 2;
        } else if (rb[1] != '\0') {
            return false;
        }
    } else {
        const char *colon = strchr(rest, ':');
        size_t hlen = colon ? (size_t)(colon - rest) : strlen(rest);
        if (hlen == 0u || hlen >= sizeof(out->host)) {
            return false;
        }
        memcpy(out->host, rest, hlen);
        out->host[hlen] = '\0';
        if (colon) {
            port_str = colon + 1;
        }
    }

    bool explicit_port = false;
    if (port_str) {
        if (port_str[0] == '\0') {
            return false;
        }
        char *endp = NULL;
        long p = strtol(port_str, &endp, 10);
        if (!endp || *endp != '\0' || p <= 0 || p > 65535) {
            return false;
        }
        out->port = (uint16_t)p;
        explicit_port = true;
    }

    if (out->is_ipv6) {
        if (explicit_port) {
            (void)snprintf(out->host_header, sizeof(out->host_header), "[%s]:%u", out->host, (unsigned)out->port);
        } else {
            (void)snprintf(out->host_header, sizeof(out->host_header), "[%s]", out->host);
        }
    } else {
        bool is_default = (out->is_https && out->port == 443u) || (!out->is_https && out->port == 80u);
        if (!is_default || explicit_port) {
            (void)snprintf(out->host_header, sizeof(out->host_header), "%s:%u", out->host, (unsigned)out->port);
        } else {
            (void)snprintf(out->host_header, sizeof(out->host_header), "%s", out->host);
        }
    }
    return true;
}

static bool url_is_loopback(const char *url) {
    FcParsedUrl parsed;
    if (!parse_base_url(url, &parsed)) {
        return false;
    }
    return is_loopback_host(parsed.host);
}

static void detect_home_dir_fallback(const char *in_home, char out[512]) {
    if (in_home && in_home[0] != '\0') {
        (void)snprintf(out, 512u, "%s", in_home);
        return;
    }
#ifdef _WIN32
    const char *env_home = getenv("USERPROFILE");
    if (!env_home || env_home[0] == '\0') {
        env_home = getenv("HOME");
    }
    if (env_home && env_home[0] != '\0') {
        (void)snprintf(out, 512u, "%s", env_home);
        return;
    }
    const char *hd = getenv("HOMEDRIVE");
    const char *hp = getenv("HOMEPATH");
    if (hd && hd[0] != '\0' && hp && hp[0] != '\0') {
        (void)snprintf(out, 512u, "%s%s", hd, hp);
        return;
    }
    const char *tmp = getenv("TEMP");
    (void)snprintf(out, 512u, "%s", (tmp && tmp[0] != '\0') ? tmp : ".");
#else
    const char *env_home = getenv("HOME");
    if (env_home && env_home[0] != '\0') {
        (void)snprintf(out, 512u, "%s", env_home);
        return;
    }
    struct passwd *pw = getpwuid(getuid());
    if (pw && pw->pw_dir && pw->pw_dir[0] != '\0') {
        (void)snprintf(out, 512u, "%s", pw->pw_dir);
        return;
    }
    (void)snprintf(out, 512u, "/tmp");
#endif
}

static int resolve_default_port(int default_port) {
    if (default_port > 0 && default_port <= 65535) {
        return default_port;
    }
    const char *env_port = getenv("FASTCONTROL_PORT");
    if (env_port && env_port[0] != '\0') {
        char *endp = NULL;
        long p = strtol(env_port, &endp, 10);
        if (endp && *endp == '\0' && p > 0 && p <= 65535) {
            return (int)p;
        }
    }
    return DEFAULT_PORT;
}

static bool read_local_token_file(const char *home_dir, char out_tok[128]) {
    out_tok[0] = '\0';
    char path[768];
#ifdef _WIN32
    int n = snprintf(path, sizeof(path), "%s\\.fastcontrol\\token", home_dir);
#else
    int n = snprintf(path, sizeof(path), "%s/.fastcontrol/token", home_dir);
#endif
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return false;
    }
    uint8_t *raw = NULL;
    size_t raw_len = 0u;
    if (!read_file_bounded(path, FC_CLIENT_MAX_TOKEN_BYTES, &raw, &raw_len) || !raw) {
        return false;
    }
    char buf[256];
    size_t copy_n = raw_len < sizeof(buf) - 1u ? raw_len : sizeof(buf) - 1u;
    memcpy(buf, raw, copy_n);
    buf[copy_n] = '\0';
    free(raw);
    trim_ascii_inplace(buf);
    if (buf[0] == '\0' || strlen(buf) >= 128u || has_ctl_or_crlf(buf)) {
        return false;
    }
    (void)snprintf(out_tok, 128u, "%s", buf);
    return true;
}

static bool str_contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    size_t hlen = strlen(haystack);
    if (nlen > hlen) {
        return false;
    }
    for (size_t i = 0u; i + nlen <= hlen; i++) {
        if (strncasecmp(haystack + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static size_t parse_servers_json_file(
    const char *path,
    FcGuiServerEntry *out_entries,
    size_t max_entries,
    size_t cur_count
) {
    uint8_t *raw = NULL;
    size_t raw_len = 0u;
    if (!read_file_bounded(path, FC_CLIENT_MAX_SERVERS_JSON_BYTES, &raw, &raw_len) || !raw) {
        return cur_count;
    }

    yyjson_doc *doc = yyjson_read((const char *)raw, raw_len, 0);
    free(raw);
    if (!doc) {
        return cur_count;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_arr(root)) {
        yyjson_doc_free(doc);
        return cur_count;
    }

    size_t idx = 0u;
    size_t max_i = 0u;
    yyjson_val *item = NULL;
    yyjson_arr_foreach(root, idx, max_i, item) {
        if (cur_count >= max_entries) {
            break;
        }
        if (!yyjson_is_obj(item)) {
            continue;
        }
        const char *url = yyjson_get_str(yyjson_obj_get(item, "url"));
        char norm_url[256];
        if (!url || !copy_normalized_base_url(url, norm_url)) {
            continue;
        }

        const char *id = yyjson_get_str(yyjson_obj_get(item, "id"));
        const char *name = yyjson_get_str(yyjson_obj_get(item, "name"));
        const char *token = yyjson_get_str(yyjson_obj_get(item, "token"));
        const char *pin = yyjson_get_str(yyjson_obj_get(item, "pin"));

        /* Deduplicate against already loaded entries by id or primary url. */
        bool dup = false;
        for (size_t k = 0u; k < cur_count; k++) {
            if ((id && id[0] != '\0' && out_entries[k].id[0] != '\0' &&
                 strcasecmp(out_entries[k].id, id) == 0) ||
                strcmp(out_entries[k].url, norm_url) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }

        FcGuiServerEntry *ent = &out_entries[cur_count];
        memset(ent, 0, sizeof(*ent));
        if (id && id[0] != '\0') {
            (void)snprintf(ent->id, sizeof(ent->id), "%s", id);
        }
        if (name && name[0] != '\0') {
            (void)snprintf(ent->name, sizeof(ent->name), "%s", name);
        } else if (ent->id[0] != '\0') {
            (void)snprintf(ent->name, sizeof(ent->name), "%s", ent->id);
        } else {
            (void)snprintf(ent->name, sizeof(ent->name), "%s", norm_url);
        }
        (void)snprintf(ent->url, sizeof(ent->url), "%s", norm_url);

        if (token && token[0] != '\0' && !has_ctl_or_crlf(token)) {
            (void)snprintf(ent->token, sizeof(ent->token), "%s", token);
        }
        if (pin && pin[0] != '\0') {
            char norm_pin[65];
            if (normalize_pin_hex(pin, norm_pin)) {
                memcpy(ent->pin, norm_pin, sizeof(ent->pin));
            }
        }

        yyjson_val *alts = yyjson_obj_get(item, "alts");
        if (alts && yyjson_is_arr(alts)) {
            size_t aidx = 0u;
            size_t amax = 0u;
            yyjson_val *aitem = NULL;
            yyjson_arr_foreach(alts, aidx, amax, aitem) {
                if (ent->alt_count >= 8u) {
                    break;
                }
                const char *au = yyjson_get_str(aitem);
                char norm_alt[256];
                if (!au || !copy_normalized_base_url(au, norm_alt)) {
                    continue;
                }
                if (strcmp(norm_alt, ent->url) == 0) {
                    continue;
                }
                bool alt_dup = false;
                for (size_t ak = 0u; ak < ent->alt_count; ak++) {
                    if (strcmp(ent->alts[ak], norm_alt) == 0) {
                        alt_dup = true;
                        break;
                    }
                }
                if (!alt_dup) {
                    (void)snprintf(ent->alts[ent->alt_count], sizeof(ent->alts[0]), "%s", norm_alt);
                    ent->alt_count++;
                }
            }
        }

        ent->is_local = url_is_loopback(ent->url) ||
                        (ent->id[0] != '\0' &&
                         (strcasecmp(ent->id, "this-mac") == 0 ||
                          strcasecmp(ent->id, "this-pc") == 0 ||
                          strcasecmp(ent->id, "local") == 0));

        cur_count++;
    }

    yyjson_doc_free(doc);
    return cur_count;
}

size_t fc_gui_client_discover_servers(const char *home_dir,
                                      int default_port,
                                      FcGuiServerEntry *out_entries,
                                      size_t max_entries) {
    if (!out_entries || max_entries == 0u) {
        return 0u;
    }
    char home[512];
    detect_home_dir_fallback(home_dir, home);
    int port = resolve_default_port(default_port);

    char paths[3][768];
    size_t path_count = 0u;
#ifdef __APPLE__
    (void)snprintf(paths[path_count++], sizeof(paths[0]), "%s/.fastcontrol/mac-client-servers.json", home);
    (void)snprintf(paths[path_count++], sizeof(paths[0]), "%s/.fastcontrol/client-servers.json", home);
#elif defined(_WIN32)
    (void)snprintf(paths[path_count++], sizeof(paths[0]), "%s\\.fastcontrol\\win-client-servers.json", home);
    (void)snprintf(paths[path_count++], sizeof(paths[0]), "%s\\.fastcontrol\\client-servers.json", home);
#else
    (void)snprintf(paths[path_count++], sizeof(paths[0]), "%s/.fastcontrol/client-servers.json", home);
    (void)snprintf(paths[path_count++], sizeof(paths[0]), "%s/.fastcontrol/mac-client-servers.json", home);
    (void)snprintf(paths[path_count++], sizeof(paths[0]), "%s/.fastcontrol/win-client-servers.json", home);
#endif

    size_t count = 0u;
    for (size_t i = 0u; i < path_count && count < max_entries; i++) {
        size_t before = count;
        count = parse_servers_json_file(paths[i], out_entries, max_entries, count);
        if (count > before && i == 0u) {
            /* Primary platform server store loaded successfully; also merge generic fallback if present. */
            continue;
        }
    }

    char local_tok[128];
    bool has_local_tok = read_local_token_file(home, local_tok);

    char local_url[96];
    (void)snprintf(local_url, sizeof(local_url), "http://127.0.0.1:%d", port);

    bool found_local_port = false;
    for (size_t i = 0u; i < count; i++) {
        if (out_entries[i].is_local && out_entries[i].token[0] == '\0' && has_local_tok) {
            (void)snprintf(out_entries[i].token, sizeof(out_entries[i].token), "%s", local_tok);
        }
        if (strcmp(out_entries[i].url, local_url) == 0) {
            found_local_port = true;
        }
    }

    if (!found_local_port && count < max_entries) {
        FcGuiServerEntry *loc = &out_entries[count++];
        memset(loc, 0, sizeof(*loc));
        (void)snprintf(loc->id, sizeof(loc->id), "local");
        (void)snprintf(loc->name, sizeof(loc->name), "Local");
        (void)snprintf(loc->url, sizeof(loc->url), "%s", local_url);
        if (has_local_tok) {
            (void)snprintf(loc->token, sizeof(loc->token), "%s", local_tok);
        }
        loc->is_local = true;
    }

    return count;
}

static bool entry_has_url(const FcGuiServerEntry *e, const char *norm_url) {
    if (!e || !norm_url) {
        return false;
    }
    if (strcmp(e->url, norm_url) == 0) {
        return true;
    }
    for (size_t i = 0u; i < e->alt_count; i++) {
        if (strcmp(e->alts[i], norm_url) == 0) {
            return true;
        }
    }
    return false;
}

bool fc_gui_client_resolve_target(const char *home_dir,
                                  int default_port,
                                  const char *target_selector,
                                  const char *explicit_url,
                                  const char *explicit_token,
                                  const char *explicit_pin,
                                  FcGuiServerEntry *out_entry,
                                  char *err_buf,
                                  size_t err_cap) {
    if (!out_entry) {
        set_err(err_buf, err_cap, "Output server entry is null");
        return false;
    }
    memset(out_entry, 0, sizeof(*out_entry));
    set_err(err_buf, err_cap, "");

    char home[512];
    detect_home_dir_fallback(home_dir, home);
    int port = resolve_default_port(default_port);

    FcGuiServerEntry discovered[32];
    size_t dcount = fc_gui_client_discover_servers(home, port, discovered, 32u);

    const char *env_url = getenv("FASTCONTROL_URL");
    const char *env_tok = getenv("FASTCONTROL_TOKEN");
    const char *env_pin = getenv("FASTCONTROL_PIN");
    const char *env_target = getenv("FASTCONTROL_TARGET");

    const char *use_url = (explicit_url && explicit_url[0] != '\0') ? explicit_url : NULL;
    const char *use_sel = (target_selector && target_selector[0] != '\0') ? target_selector : NULL;
    if (!use_url && !use_sel) {
        if (env_url && env_url[0] != '\0') {
            use_url = env_url;
        } else if (env_target && env_target[0] != '\0') {
            use_sel = env_target;
        }
    }

    const char *override_tok = (explicit_token && explicit_token[0] != '\0')
        ? explicit_token
        : ((env_tok && env_tok[0] != '\0') ? env_tok : NULL);
    const char *override_pin = (explicit_pin && explicit_pin[0] != '\0')
        ? explicit_pin
        : ((env_pin && env_pin[0] != '\0') ? env_pin : NULL);

    if (use_url) {
        char norm_url[256];
        if (!copy_normalized_base_url(use_url, norm_url)) {
            set_err(err_buf, err_cap, "Invalid target URL (expected http:// or https:// host[:port])");
            return false;
        }
        (void)snprintf(out_entry->id, sizeof(out_entry->id), "explicit");
        (void)snprintf(out_entry->name, sizeof(out_entry->name), "%s", norm_url);
        (void)snprintf(out_entry->url, sizeof(out_entry->url), "%s", norm_url);
        out_entry->is_local = url_is_loopback(norm_url);

        /* Inherit token/pin from matching saved server entry if not overridden. */
        for (size_t i = 0u; i < dcount; i++) {
            if (entry_has_url(&discovered[i], norm_url)) {
                if (discovered[i].token[0] != '\0') {
                    (void)snprintf(out_entry->token, sizeof(out_entry->token), "%s", discovered[i].token);
                }
                if (discovered[i].pin[0] != '\0') {
                    (void)snprintf(out_entry->pin, sizeof(out_entry->pin), "%s", discovered[i].pin);
                }
                break;
            }
        }
        if (out_entry->is_local && out_entry->token[0] == '\0') {
            (void)read_local_token_file(home, out_entry->token);
        }
    } else if (!use_sel || strcasecmp(use_sel, "local") == 0) {
        /* Prefer local entry matching requested port, then any local entry. */
        char want_local_url[96];
        (void)snprintf(want_local_url, sizeof(want_local_url), "http://127.0.0.1:%d", port);

        const FcGuiServerEntry *chosen = NULL;
        for (size_t i = 0u; i < dcount; i++) {
            if (strcmp(discovered[i].url, want_local_url) == 0) {
                chosen = &discovered[i];
                break;
            }
        }
        if (!chosen) {
            for (size_t i = 0u; i < dcount; i++) {
                if (discovered[i].is_local) {
                    chosen = &discovered[i];
                    break;
                }
            }
        }
        if (chosen) {
            *out_entry = *chosen;
        } else {
            (void)snprintf(out_entry->id, sizeof(out_entry->id), "local");
            (void)snprintf(out_entry->name, sizeof(out_entry->name), "Local");
            (void)snprintf(out_entry->url, sizeof(out_entry->url), "%s", want_local_url);
            (void)read_local_token_file(home, out_entry->token);
            out_entry->is_local = true;
        }
    } else {
        /* Match target selector: 1) exact id, 2) exact name (ci), 3) unique substring (ci). */
        const FcGuiServerEntry *matched = NULL;

        for (size_t i = 0u; i < dcount; i++) {
            if (discovered[i].id[0] != '\0' && strcasecmp(discovered[i].id, use_sel) == 0) {
                matched = &discovered[i];
                break;
            }
        }
        if (!matched) {
            for (size_t i = 0u; i < dcount; i++) {
                if (discovered[i].name[0] != '\0' && strcasecmp(discovered[i].name, use_sel) == 0) {
                    matched = &discovered[i];
                    break;
                }
            }
        }
        if (!matched) {
            size_t sub_matches = 0u;
            const FcGuiServerEntry *sub_first = NULL;
            for (size_t i = 0u; i < dcount; i++) {
                if (str_contains_ci(discovered[i].name, use_sel) ||
                    str_contains_ci(discovered[i].id, use_sel)) {
                    sub_matches++;
                    if (!sub_first) {
                        sub_first = &discovered[i];
                    }
                }
            }
            if (sub_matches == 1u) {
                matched = sub_first;
            } else if (sub_matches > 1u) {
                if (err_buf && err_cap > 0u) {
                    (void)snprintf(err_buf, err_cap,
                                   "Target '%s' is ambiguous (%zu matching hosts); specify an exact id or name",
                                   use_sel, sub_matches);
                }
                return false;
            }
        }

        if (!matched) {
            if (err_buf && err_cap > 0u) {
                (void)snprintf(err_buf, err_cap,
                               "Target '%s' not found; run 'fastcontrol gui targets' to list hosts",
                               use_sel);
            }
            return false;
        }
        *out_entry = *matched;
    }

    /* Apply explicit token/pin overrides when supplied. */
    if (override_tok) {
        if (has_ctl_or_crlf(override_tok) || strlen(override_tok) >= sizeof(out_entry->token)) {
            set_err(err_buf, err_cap, "Invalid auth token format");
            return false;
        }
        (void)snprintf(out_entry->token, sizeof(out_entry->token), "%s", override_tok);
    }
    if (override_pin) {
        char norm_pin[65];
        if (!normalize_pin_hex(override_pin, norm_pin)) {
            set_err(err_buf, err_cap, "Invalid SPKI pin (expected 64 hex characters)");
            return false;
        }
        memcpy(out_entry->pin, norm_pin, sizeof(out_entry->pin));
    }

    return true;
}

/* =========================================================================
 * Working-URL Failover Cache
 * ========================================================================= */

static void cache_key_for_target(const FcGuiServerEntry *target, char out[256]) {
    if (target->id[0] != '\0') {
        (void)snprintf(out, 256u, "%s|%s", target->id, target->url);
    } else {
        (void)snprintf(out, 256u, "%s", target->url);
    }
}

static bool url_cache_get(const FcGuiServerEntry *target, char out_url[256]) {
    out_url[0] = '\0';
    char key[256];
    cache_key_for_target(target, key);
    bool found = false;
    pthread_mutex_lock(&g_url_cache_mu);
    for (size_t i = 0u; i < FC_CLIENT_URL_CACHE_CAP; i++) {
        if (g_url_cache[i].key[0] != '\0' && strcmp(g_url_cache[i].key, key) == 0) {
            (void)snprintf(out_url, 256u, "%s", g_url_cache[i].working_url);
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_url_cache_mu);
    return found;
}

static void url_cache_put(const FcGuiServerEntry *target, const char *working_url) {
    if (!target || !working_url || working_url[0] == '\0') {
        return;
    }
    char key[256];
    cache_key_for_target(target, key);
    uint64_t now = monotonic_ms();

    pthread_mutex_lock(&g_url_cache_mu);
    size_t slot = 0u;
    uint64_t oldest = UINT64_MAX;
    bool matched = false;
    for (size_t i = 0u; i < FC_CLIENT_URL_CACHE_CAP; i++) {
        if (g_url_cache[i].key[0] != '\0' && strcmp(g_url_cache[i].key, key) == 0) {
            slot = i;
            matched = true;
            break;
        }
        if (g_url_cache[i].key[0] == '\0') {
            slot = i;
            oldest = 0u;
        } else if (g_url_cache[i].updated_ms < oldest) {
            oldest = g_url_cache[i].updated_ms;
            slot = i;
        }
    }
    (void)matched;
    (void)snprintf(g_url_cache[slot].key, sizeof(g_url_cache[slot].key), "%s", key);
    (void)snprintf(g_url_cache[slot].working_url, sizeof(g_url_cache[slot].working_url), "%s", working_url);
    g_url_cache[slot].updated_ms = now;
    pthread_mutex_unlock(&g_url_cache_mu);
}

/* =========================================================================
 * Non-Blocking TCP + OpenSSL SPKI-Pinned Transport
 * ========================================================================= */

static int remaining_ms_until(uint64_t deadline_ms) {
    uint64_t now = monotonic_ms();
    if (now >= deadline_ms) {
        return 0;
    }
    uint64_t rem = deadline_ms - now;
    return (rem > (uint64_t)INT_MAX) ? INT_MAX : (int)rem;
}

static bool poll_fd_until(int fd, short events, uint64_t deadline_ms, bool *out_timed_out) {
    if (out_timed_out) {
        *out_timed_out = false;
    }
    for (;;) {
        int rem = remaining_ms_until(deadline_ms);
        if (rem <= 0) {
            if (out_timed_out) {
                *out_timed_out = true;
            }
            return false;
        }
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = events;
        pfd.revents = 0;
        int pr = poll(&pfd, 1u, rem);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (pr == 0) {
            if (out_timed_out) {
                *out_timed_out = true;
            }
            return false;
        }
        if ((pfd.revents & POLLNVAL) != 0) {
            return false;
        }
        return true;
    }
}

static int tcp_connect_timeout(
    const char *host,
    uint16_t port,
    uint32_t connect_timeout_ms,
    bool *out_timed_out,
    char *err_buf,
    size_t err_cap
) {
    if (out_timed_out) {
        *out_timed_out = false;
    }
    char port_str[16];
    (void)snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    if (is_ip_literal(host)) {
        hints.ai_flags = AI_NUMERICHOST;
    }

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, port_str, &hints, &res);
    if (gai != 0 || !res) {
        if (err_buf && err_cap > 0u) {
            (void)snprintf(err_buf, err_cap, "Failed to resolve host '%s'", host);
        }
        return -1;
    }

    uint64_t deadline = monotonic_ms() + (uint64_t)connect_timeout_ms;
    int connected_fd = -1;
    int last_err = ECONNREFUSED;

    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        int rem = remaining_ms_until(deadline);
        if (rem <= 0) {
            if (out_timed_out) {
                *out_timed_out = true;
            }
            last_err = ETIMEDOUT;
            break;
        }

        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            last_err = errno;
            continue;
        }
        (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) {
            (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        }
        int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, (socklen_t)sizeof(one));
#ifdef SO_NOSIGPIPE
        (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, (socklen_t)sizeof(one));
#endif

        int rc = connect(fd, ai->ai_addr, (socklen_t)ai->ai_addrlen);
        if (rc == 0) {
            connected_fd = fd;
            break;
        }
        if (errno == EINPROGRESS || errno == EWOULDBLOCK) {
            bool to = false;
            if (poll_fd_until(fd, POLLOUT, deadline, &to)) {
                int so_err = 0;
                socklen_t slen = (socklen_t)sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                    connected_fd = fd;
                    break;
                }
                last_err = (so_err != 0) ? so_err : ECONNREFUSED;
            } else {
                if (to) {
                    if (out_timed_out) {
                        *out_timed_out = true;
                    }
                    last_err = ETIMEDOUT;
                } else {
                    last_err = errno;
                }
            }
        } else {
            last_err = errno;
        }
        close(fd);
    }

    freeaddrinfo(res);
    if (connected_fd < 0 && err_buf && err_cap > 0u) {
        (void)snprintf(err_buf, err_cap, "Connect to %s:%u failed (%s)",
                       host, (unsigned)port, strerror(last_err));
    }
    return connected_fd;
}

static bool io_write_all_deadline(
    int fd,
    SSL *ssl,
    const void *buf,
    size_t len,
    uint64_t deadline_ms,
    bool *out_timed_out
) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0u;
    while (sent < len) {
        if (remaining_ms_until(deadline_ms) <= 0) {
            if (out_timed_out) {
                *out_timed_out = true;
            }
            return false;
        }
        if (ssl) {
            int chunk = (len - sent > 65536u) ? 65536 : (int)(len - sent);
            int n = SSL_write(ssl, p + sent, chunk);
            if (n > 0) {
                sent += (size_t)n;
                continue;
            }
            int serr = SSL_get_error(ssl, n);
            if (serr == SSL_ERROR_WANT_READ) {
                if (!poll_fd_until(fd, POLLIN, deadline_ms, out_timed_out)) {
                    return false;
                }
                continue;
            }
            if (serr == SSL_ERROR_WANT_WRITE) {
                if (!poll_fd_until(fd, POLLOUT, deadline_ms, out_timed_out)) {
                    return false;
                }
                continue;
            }
            return false;
        } else {
            int flags = 0;
#ifdef MSG_NOSIGNAL
            flags = MSG_NOSIGNAL;
#endif
            ssize_t n = send(fd, p + sent, len - sent, flags);
            if (n > 0) {
                sent += (size_t)n;
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (!poll_fd_until(fd, POLLOUT, deadline_ms, out_timed_out)) {
                    return false;
                }
                continue;
            }
            return false;
        }
    }
    return true;
}

/* Returns >0 bytes read, 0 on clean EOF, -1 on error (check *out_timed_out). */
static ssize_t io_read_some_deadline(
    int fd,
    SSL *ssl,
    void *buf,
    size_t cap,
    uint64_t deadline_ms,
    bool *out_timed_out
) {
    for (;;) {
        if (remaining_ms_until(deadline_ms) <= 0) {
            if (out_timed_out) {
                *out_timed_out = true;
            }
            return -1;
        }
        if (ssl) {
            int want = (cap > 65536u) ? 65536 : (int)cap;
            int n = SSL_read(ssl, buf, want);
            if (n > 0) {
                return (ssize_t)n;
            }
            int serr = SSL_get_error(ssl, n);
            if (serr == SSL_ERROR_ZERO_RETURN) {
                return 0;
            }
            if (serr == SSL_ERROR_WANT_READ) {
                if (!poll_fd_until(fd, POLLIN, deadline_ms, out_timed_out)) {
                    return -1;
                }
                continue;
            }
            if (serr == SSL_ERROR_WANT_WRITE) {
                if (!poll_fd_until(fd, POLLOUT, deadline_ms, out_timed_out)) {
                    return -1;
                }
                continue;
            }
            if (n == 0 && serr == SSL_ERROR_SYSCALL && errno == 0) {
                return 0;
            }
            return -1;
        } else {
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
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!poll_fd_until(fd, POLLIN, deadline_ms, out_timed_out)) {
                    return -1;
                }
                continue;
            }
            return -1;
        }
    }
}

/* =========================================================================
 * HTTP Response Parsing (Headers, X-FC-* Metadata, Content-Length, Chunked)
 * ========================================================================= */

typedef struct FcHeaderMeta {
    bool has_content_length;
    size_t content_length;
    bool is_chunked;
} FcHeaderMeta;

static void parse_response_header_line(
    const char *line,
    size_t line_len,
    FcGuiHttpResp *resp,
    FcHeaderMeta *meta
) {
    const char *colon = (const char *)memchr(line, ':', line_len);
    if (!colon) {
        return;
    }
    size_t klen = (size_t)(colon - line);
    const char *vstart = colon + 1;
    size_t vlen = line_len - klen - 1u;
    while (vlen > 0u && (*vstart == ' ' || *vstart == '\t')) {
        vstart++;
        vlen--;
    }
    while (vlen > 0u && (vstart[vlen - 1u] == ' ' || vstart[vlen - 1u] == '\t')) {
        vlen--;
    }

    char val[256];
    size_t vcopy = (vlen < sizeof(val) - 1u) ? vlen : sizeof(val) - 1u;
    memcpy(val, vstart, vcopy);
    val[vcopy] = '\0';

    if (klen == 12u && strncasecmp(line, "Content-Type", 12u) == 0) {
        (void)snprintf(resp->content_type, sizeof(resp->content_type), "%s", val);
    } else if (klen == 14u && strncasecmp(line, "Content-Length", 14u) == 0) {
        char *endp = NULL;
        unsigned long long cl = strtoull(val, &endp, 10);
        if (endp && *endp == '\0') {
            meta->has_content_length = true;
            meta->content_length = (size_t)cl;
        }
    } else if (klen == 17u && strncasecmp(line, "Transfer-Encoding", 17u) == 0) {
        if (str_contains_ci(val, "chunked")) {
            meta->is_chunked = true;
        }
    } else if (klen == 4u && strncasecmp(line, "ETag", 4u) == 0) {
        (void)snprintf(resp->etag, sizeof(resp->etag), "%s", val);
    } else if (klen == 16u && strncasecmp(line, "X-FC-Snapshot-Id", 16u) == 0) {
        (void)snprintf(resp->header_snapshot_id, sizeof(resp->header_snapshot_id), "%s", val);
    } else if (klen == 15u && strncasecmp(line, "X-FC-Frame-Hash", 15u) == 0) {
        (void)snprintf(resp->header_frame_hash, sizeof(resp->header_frame_hash), "%s", val);
    } else if (klen == 20u && strncasecmp(line, "X-FC-Perceptual-Hash", 20u) == 0) {
        (void)snprintf(resp->header_dhash, sizeof(resp->header_dhash), "%s", val);
    } else if (klen == 16u && strncasecmp(line, "X-FC-Changed-Pct", 16u) == 0) {
        resp->header_changed_pct = strtod(val, NULL);
    } else if (klen == 13u && strncasecmp(line, "X-FC-Origin-X", 13u) == 0) {
        resp->header_transform.origin_x = strtod(val, NULL);
    } else if (klen == 13u && strncasecmp(line, "X-FC-Origin-Y", 13u) == 0) {
        resp->header_transform.origin_y = strtod(val, NULL);
    } else if (klen == 13u && strncasecmp(line, "X-FC-Source-W", 13u) == 0) {
        resp->header_transform.source_w = strtod(val, NULL);
    } else if (klen == 13u && strncasecmp(line, "X-FC-Source-H", 13u) == 0) {
        resp->header_transform.source_h = strtod(val, NULL);
    } else if (klen == 14u && strncasecmp(line, "X-FC-Backing-W", 14u) == 0) {
        resp->header_transform.backing_w = (uint32_t)strtoul(val, NULL, 10);
    } else if (klen == 14u && strncasecmp(line, "X-FC-Backing-H", 14u) == 0) {
        resp->header_transform.backing_h = (uint32_t)strtoul(val, NULL, 10);
    } else if (klen == 12u && strncasecmp(line, "X-FC-Image-W", 12u) == 0) {
        resp->header_transform.image_w = (uint32_t)strtoul(val, NULL, 10);
    } else if (klen == 12u && strncasecmp(line, "X-FC-Image-H", 12u) == 0) {
        resp->header_transform.image_h = (uint32_t)strtoul(val, NULL, 10);
    } else if (klen == 14u && strncasecmp(line, "X-FC-Dpi-Scale", 14u) == 0) {
        resp->header_transform.dpi_scale = strtod(val, NULL);
    } else if (klen == 14u && strncasecmp(line, "X-FC-Window-Id", 14u) == 0) {
        resp->header_transform.window_id = (uint32_t)strtoul(val, NULL, 10);
    } else if (klen == 15u && strncasecmp(line, "X-FC-Display-Id", 15u) == 0) {
        resp->header_transform.display_id = (uint32_t)strtoul(val, NULL, 10);
    } else if (klen == 16u && strncasecmp(line, "X-FC-Coord-Space", 16u) == 0) {
        (void)snprintf(resp->header_transform.coord_space_name,
                       sizeof(resp->header_transform.coord_space_name), "%s", val);
    } else if (klen == 12u && strncasecmp(line, "X-FC-Cropped", 12u) == 0) {
        resp->header_transform.cropped = (strcmp(val, "1") == 0 || strcasecmp(val, "true") == 0);
    }
}

static bool decode_chunked_body(
    const uint8_t *raw,
    size_t raw_len,
    StrBuf *out,
    bool *out_complete
) {
    *out_complete = false;
    size_t pos = 0u;
    for (;;) {
        /* Find CRLF ending chunk-size line. */
        size_t line_end = pos;
        bool found_crlf = false;
        while (line_end + 1u < raw_len) {
            if (raw[line_end] == '\r' && raw[line_end + 1u] == '\n') {
                found_crlf = true;
                break;
            }
            line_end++;
        }
        if (!found_crlf) {
            return true; /* Need more bytes. */
        }

        /* Parse hex chunk size, ignoring optional ';ext'. */
        size_t sz_len = line_end - pos;
        if (sz_len == 0u || sz_len > 64u) {
            return false;
        }
        char sz_buf[65];
        memcpy(sz_buf, raw + pos, sz_len);
        sz_buf[sz_len] = '\0';
        char *semi = strchr(sz_buf, ';');
        if (semi) {
            *semi = '\0';
        }
        trim_ascii_inplace(sz_buf);
        if (sz_buf[0] == '\0') {
            return false;
        }
        char *endp = NULL;
        unsigned long long clen = strtoull(sz_buf, &endp, 16);
        if (!endp || *endp != '\0' || clen > (unsigned long long)FC_CLIENT_MAX_RESP_BYTES) {
            return false;
        }

        pos = line_end + 2u;
        if (clen == 0u) {
            /* Expect final CRLF (or trailer headers followed by CRLFCRLF). */
            if (pos + 2u <= raw_len && raw[pos] == '\r' && raw[pos + 1u] == '\n') {
                *out_complete = true;
                return true;
            }
            for (size_t t = pos; t + 3u < raw_len; t++) {
                if (raw[t] == '\r' && raw[t + 1u] == '\n' &&
                    raw[t + 2u] == '\r' && raw[t + 3u] == '\n') {
                    *out_complete = true;
                    return true;
                }
            }
            return true; /* Need trailer terminator bytes. */
        }

        if (pos + (size_t)clen + 2u > raw_len) {
            return true; /* Need more chunk payload bytes. */
        }
        if (raw[pos + (size_t)clen] != '\r' || raw[pos + (size_t)clen + 1u] != '\n') {
            return false;
        }
        if (out->len + (size_t)clen > FC_CLIENT_MAX_RESP_BYTES) {
            return false;
        }
        if (!strbuf_append(out, raw + pos, (size_t)clen)) {
            return false;
        }
        pos += (size_t)clen + 2u;
    }
}

typedef enum FcAttemptOutcome {
    FC_ATTEMPT_OK = 0,
    FC_ATTEMPT_CONNECT_FAIL,
    FC_ATTEMPT_CONNECT_TIMEOUT,
    FC_ATTEMPT_FATAL_ERR,
    FC_ATTEMPT_TIMEOUT
} FcAttemptOutcome;

static FcAttemptOutcome execute_single_url_request(
    const char *base_url,
    const FcGuiServerEntry *target,
    const char *method,
    const char *path_and_query,
    const char *content_type,
    const char *if_none_match,
    const uint8_t *body,
    size_t body_len,
    uint32_t connect_timeout_ms,
    uint64_t deadline_ms,
    bool allow_insecure_tls,
    FcGuiHttpResp *out_resp,
    char *err_buf,
    size_t err_cap
) {
    FcParsedUrl u;
    if (!parse_base_url(base_url, &u)) {
        set_err(err_buf, err_cap, "Invalid target endpoint URL");
        return FC_ATTEMPT_FATAL_ERR;
    }

    char expected_pin[65];
    expected_pin[0] = '\0';
    bool has_valid_pin = (target->pin[0] != '\0' && normalize_pin_hex(target->pin, expected_pin));

    /* Security policy:
     * - HTTPS requires valid 64-char SPKI pin unless CLI --insecure is explicitly set.
     * - Never downgrade a pinned target to non-loopback plain HTTP.
     * - Plain HTTP is allowed for loopback and user-saved 0600 server entries without pin. */
    if (u.is_https) {
        if (!allow_insecure_tls && !has_valid_pin) {
            set_err(err_buf, err_cap, "HTTPS target requires a 64-char SPKI SHA-256 pin (refusing unpinned TLS)");
            return FC_ATTEMPT_FATAL_ERR;
        }
    } else {
        if (!allow_insecure_tls && has_valid_pin && !is_loopback_host(u.host)) {
            set_err(err_buf, err_cap, "Refusing plain HTTP downgrade on pinned remote host");
            return FC_ATTEMPT_FATAL_ERR;
        }
    }

    bool timed_out = false;
    int fd = tcp_connect_timeout(u.host, u.port, connect_timeout_ms, &timed_out, err_buf, err_cap);
    if (fd < 0) {
        return timed_out ? FC_ATTEMPT_CONNECT_TIMEOUT : FC_ATTEMPT_CONNECT_FAIL;
    }

    SSL_CTX *ssl_ctx = NULL;
    SSL *ssl = NULL;
    FcAttemptOutcome outcome = FC_ATTEMPT_FATAL_ERR;
    StrBuf req_buf;
    StrBuf raw_resp;
    strbuf_init(&req_buf);
    strbuf_init(&raw_resp);

    if (u.is_https) {
        ssl_ctx = SSL_CTX_new(TLS_client_method());
        if (!ssl_ctx) {
            set_err(err_buf, err_cap, "Failed to create OpenSSL client context");
            goto cleanup;
        }
        SSL_CTX_set_min_proto_version(ssl_ctx, TLS1_2_VERSION);
        SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_COMPRESSION);
        SSL_CTX_set_verify(ssl_ctx, SSL_VERIFY_NONE, NULL);

        ssl = SSL_new(ssl_ctx);
        if (!ssl) {
            set_err(err_buf, err_cap, "Failed to create OpenSSL TLS session");
            goto cleanup;
        }
        if (!is_ip_literal(u.host)) {
            (void)SSL_set_tlsext_host_name(ssl, u.host);
        }
#ifdef _WIN32
        SSL_set_fd(ssl, (int)fc_win_fd_to_socket(fd));
#else
        SSL_set_fd(ssl, fd);
#endif

        for (;;) {
            int cr = SSL_connect(ssl);
            if (cr == 1) {
                break;
            }
            int serr = SSL_get_error(ssl, cr);
            if (serr == SSL_ERROR_WANT_READ || serr == SSL_ERROR_WANT_WRITE) {
                bool hs_to = false;
                if (!poll_fd_until(fd, (serr == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT, deadline_ms, &hs_to)) {
                    set_err(err_buf, err_cap, hs_to ? "TLS handshake timed out" : "TLS handshake I/O error");
                    outcome = hs_to ? FC_ATTEMPT_TIMEOUT : FC_ATTEMPT_FATAL_ERR;
                    goto cleanup;
                }
                continue;
            }
            set_err(err_buf, err_cap, "TLS handshake failed");
            outcome = FC_ATTEMPT_FATAL_ERR;
            goto cleanup;
        }

        if (!allow_insecure_tls) {
            X509 *peer = SSL_get1_peer_certificate(ssl);
            if (!peer) {
                set_err(err_buf, err_cap, "TLS peer presented no certificate");
                outcome = FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
            char actual_pin[65];
            bool pin_ok = tls_x509_spki_pin_hex(peer, actual_pin);
            X509_free(peer);
            if (!pin_ok) {
                set_err(err_buf, err_cap, "Failed to compute peer certificate SPKI SHA-256 pin");
                outcome = FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
            if (!constant_time_eq(actual_pin, 64u, expected_pin, 64u)) {
                if (err_buf && err_cap > 0u) {
                    (void)snprintf(err_buf, err_cap,
                                   "TLS SPKI pin mismatch for %s (got %.16s..., expected %.16s...)",
                                   u.host, actual_pin, expected_pin);
                }
                outcome = FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
        }
    }

    /* Construct HTTP/1.1 request headers. */
    bool ok = strbuf_reserve(&req_buf, 512u);
    ok = ok && strbuf_append_str(&req_buf, method) &&
               strbuf_append_str(&req_buf, " ") &&
               strbuf_append_str(&req_buf, path_and_query) &&
               strbuf_append_str(&req_buf, " HTTP/1.1\r\nHost: ") &&
               strbuf_append_str(&req_buf, u.host_header) &&
               strbuf_append_str(&req_buf, "\r\nUser-Agent: fastcontrol-cli/0.7.0\r\nConnection: close\r\n");

    if (ok && target->token[0] != '\0') {
        ok = strbuf_append_str(&req_buf, "Authorization: Bearer ") &&
             strbuf_append_str(&req_buf, target->token) &&
             strbuf_append_str(&req_buf, "\r\n");
    }
    if (ok && if_none_match && if_none_match[0] != '\0') {
        ok = strbuf_append_str(&req_buf, "If-None-Match: ") &&
             strbuf_append_str(&req_buf, if_none_match) &&
             strbuf_append_str(&req_buf, "\r\n");
    }
    if (ok && ((body && body_len > 0u) || strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0)) {
        if (content_type && content_type[0] != '\0') {
            ok = strbuf_append_str(&req_buf, "Content-Type: ") &&
                 strbuf_append_str(&req_buf, content_type) &&
                 strbuf_append_str(&req_buf, "\r\n");
        }
        char cl_hdr[64];
        (void)snprintf(cl_hdr, sizeof(cl_hdr), "Content-Length: %zu\r\n", body_len);
        ok = ok && strbuf_append_str(&req_buf, cl_hdr);
    }
    ok = ok && strbuf_append_str(&req_buf, "\r\n");
    if (!ok) {
        set_err(err_buf, err_cap, "Out of memory building HTTP request");
        outcome = FC_ATTEMPT_FATAL_ERR;
        goto cleanup;
    }

    bool wr_to = false;
    if (!io_write_all_deadline(fd, ssl, req_buf.data, req_buf.len, deadline_ms, &wr_to) ||
        (body && body_len > 0u && !io_write_all_deadline(fd, ssl, body, body_len, deadline_ms, &wr_to))) {
        set_err(err_buf, err_cap, wr_to ? "HTTP request write timed out" : "HTTP request write failed");
        outcome = wr_to ? FC_ATTEMPT_TIMEOUT : FC_ATTEMPT_FATAL_ERR;
        goto cleanup;
    }

    /* Read response headers. */
    size_t hdr_end = 0u;
    bool found_hdr = false;
    uint8_t chunk[16384];

    while (!found_hdr) {
        bool rd_to = false;
        ssize_t n = io_read_some_deadline(fd, ssl, chunk, sizeof(chunk), deadline_ms, &rd_to);
        if (n < 0) {
            set_err(err_buf, err_cap, rd_to ? "HTTP response timed out" : "HTTP response read failed");
            outcome = rd_to ? FC_ATTEMPT_TIMEOUT : FC_ATTEMPT_FATAL_ERR;
            goto cleanup;
        }
        if (n == 0) {
            set_err(err_buf, err_cap, "Connection closed before HTTP response headers completed");
            outcome = FC_ATTEMPT_FATAL_ERR;
            goto cleanup;
        }
        if (!strbuf_append(&raw_resp, chunk, (size_t)n)) {
            set_err(err_buf, err_cap, "Out of memory reading HTTP response");
            outcome = FC_ATTEMPT_FATAL_ERR;
            goto cleanup;
        }
        if (raw_resp.len >= 4u) {
            for (size_t i = 0u; i + 3u < raw_resp.len; i++) {
                if (raw_resp.data[i] == '\r' && raw_resp.data[i + 1u] == '\n' &&
                    raw_resp.data[i + 2u] == '\r' && raw_resp.data[i + 3u] == '\n') {
                    hdr_end = i;
                    found_hdr = true;
                    break;
                }
            }
        }
        if (!found_hdr && raw_resp.len > FC_CLIENT_MAX_HDR_BYTES) {
            set_err(err_buf, err_cap, "HTTP response headers exceeded 64 KiB limit");
            outcome = FC_ATTEMPT_FATAL_ERR;
            goto cleanup;
        }
    }

    /* Parse status line and headers. */
    memset(out_resp, 0, sizeof(*out_resp));
    FcHeaderMeta hmeta;
    memset(&hmeta, 0, sizeof(hmeta));

    const char *line = raw_resp.data;
    const char *hdr_limit = raw_resp.data + hdr_end;
    const char *first_crlf = NULL;
    for (const char *p = line; p + 1 < hdr_limit; p++) {
        if (p[0] == '\r' && p[1] == '\n') {
            first_crlf = p;
            break;
        }
    }
    if (!first_crlf) {
        first_crlf = hdr_limit;
    }
    int status_code = 0;
    if (sscanf(line, "HTTP/%*d.%*d %d", &status_code) != 1 || status_code < 100 || status_code > 599) {
        set_err(err_buf, err_cap, "Malformed HTTP status line");
        outcome = FC_ATTEMPT_FATAL_ERR;
        goto cleanup;
    }
    out_resp->status = status_code;

    line = (first_crlf < hdr_limit) ? (first_crlf + 2) : hdr_limit;
    while (line < hdr_limit) {
        const char *eol = hdr_limit;
        for (const char *p = line; p + 1 < hdr_limit; p++) {
            if (p[0] == '\r' && p[1] == '\n') {
                eol = p;
                break;
            }
        }
        if (eol > line) {
            parse_response_header_line(line, (size_t)(eol - line), out_resp, &hmeta);
        }
        line = (eol + 2 <= hdr_limit) ? (eol + 2) : hdr_limit;
    }

    size_t body_offset = hdr_end + 4u;
    bool no_body = (status_code == 304 || status_code == 204 ||
                    (status_code >= 100 && status_code < 200) ||
                    strcmp(method, "HEAD") == 0);

    if (no_body) {
        out_resp->body = NULL;
        out_resp->body_len = 0u;
        outcome = FC_ATTEMPT_OK;
        goto cleanup;
    }

    if (hmeta.is_chunked) {
        for (;;) {
            StrBuf decoded;
            strbuf_init(&decoded);
            bool complete = false;
            const uint8_t *enc_ptr = (const uint8_t *)raw_resp.data + body_offset;
            size_t enc_len = raw_resp.len - body_offset;
            if (!decode_chunked_body(enc_ptr, enc_len, &decoded, &complete)) {
                strbuf_free(&decoded);
                set_err(err_buf, err_cap, "Malformed chunked HTTP response body");
                outcome = FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
            if (complete) {
                if (decoded.len > 0u) {
                    out_resp->body = (uint8_t *)decoded.data;
                    out_resp->body_len = decoded.len;
                } else {
                    strbuf_free(&decoded);
                    out_resp->body = (uint8_t *)calloc(1u, 1u);
                    out_resp->body_len = 0u;
                }
                outcome = FC_ATTEMPT_OK;
                goto cleanup;
            }
            strbuf_free(&decoded);

            bool rd_to = false;
            ssize_t n = io_read_some_deadline(fd, ssl, chunk, sizeof(chunk), deadline_ms, &rd_to);
            if (n < 0) {
                set_err(err_buf, err_cap, rd_to ? "HTTP chunked read timed out" : "HTTP chunked read failed");
                outcome = rd_to ? FC_ATTEMPT_TIMEOUT : FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
            if (n == 0) {
                set_err(err_buf, err_cap, "Truncated chunked HTTP response");
                outcome = FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
            if (raw_resp.len + (size_t)n > FC_CLIENT_MAX_RESP_BYTES + FC_CLIENT_MAX_HDR_BYTES) {
                set_err(err_buf, err_cap, "HTTP response exceeded 32 MiB limit");
                outcome = FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
            if (!strbuf_append(&raw_resp, chunk, (size_t)n)) {
                set_err(err_buf, err_cap, "Out of memory reading chunked response");
                outcome = FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
        }
    } else if (hmeta.has_content_length) {
        if (hmeta.content_length > FC_CLIENT_MAX_RESP_BYTES) {
            set_err(err_buf, err_cap, "HTTP Content-Length exceeded 32 MiB limit");
            outcome = FC_ATTEMPT_FATAL_ERR;
            goto cleanup;
        }
        size_t need_total = body_offset + hmeta.content_length;
        while (raw_resp.len < need_total) {
            bool rd_to = false;
            size_t want = need_total - raw_resp.len;
            if (want > sizeof(chunk)) {
                want = sizeof(chunk);
            }
            ssize_t n = io_read_some_deadline(fd, ssl, chunk, want, deadline_ms, &rd_to);
            if (n < 0) {
                set_err(err_buf, err_cap, rd_to ? "HTTP body read timed out" : "HTTP body read failed");
                outcome = rd_to ? FC_ATTEMPT_TIMEOUT : FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
            if (n == 0) {
                set_err(err_buf, err_cap, "Truncated HTTP response body");
                outcome = FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
            if (!strbuf_append(&raw_resp, chunk, (size_t)n)) {
                set_err(err_buf, err_cap, "Out of memory reading HTTP body");
                outcome = FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
        }
        uint8_t *copy = (uint8_t *)malloc(hmeta.content_length + 1u);
        if (!copy) {
            set_err(err_buf, err_cap, "Out of memory allocating response body");
            outcome = FC_ATTEMPT_FATAL_ERR;
            goto cleanup;
        }
        if (hmeta.content_length > 0u) {
            memcpy(copy, raw_resp.data + body_offset, hmeta.content_length);
        }
        copy[hmeta.content_length] = '\0';
        out_resp->body = copy;
        out_resp->body_len = hmeta.content_length;
        outcome = FC_ATTEMPT_OK;
    } else {
        /* Read until clean EOF. */
        for (;;) {
            bool rd_to = false;
            ssize_t n = io_read_some_deadline(fd, ssl, chunk, sizeof(chunk), deadline_ms, &rd_to);
            if (n < 0) {
                set_err(err_buf, err_cap, rd_to ? "HTTP body read timed out" : "HTTP body read failed");
                outcome = rd_to ? FC_ATTEMPT_TIMEOUT : FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
            if (n == 0) {
                break;
            }
            if (raw_resp.len - body_offset + (size_t)n > FC_CLIENT_MAX_RESP_BYTES) {
                set_err(err_buf, err_cap, "HTTP response exceeded 32 MiB limit");
                outcome = FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
            if (!strbuf_append(&raw_resp, chunk, (size_t)n)) {
                set_err(err_buf, err_cap, "Out of memory reading HTTP body");
                outcome = FC_ATTEMPT_FATAL_ERR;
                goto cleanup;
            }
        }
        size_t blen = raw_resp.len - body_offset;
        uint8_t *copy = (uint8_t *)malloc(blen + 1u);
        if (!copy) {
            set_err(err_buf, err_cap, "Out of memory allocating response body");
            outcome = FC_ATTEMPT_FATAL_ERR;
            goto cleanup;
        }
        if (blen > 0u) {
            memcpy(copy, raw_resp.data + body_offset, blen);
        }
        copy[blen] = '\0';
        out_resp->body = copy;
        out_resp->body_len = blen;
        outcome = FC_ATTEMPT_OK;
    }

cleanup:
    strbuf_free(&req_buf);
    strbuf_free(&raw_resp);
    if (ssl) {
        (void)SSL_shutdown(ssl);
        SSL_free(ssl);
    }
    if (ssl_ctx) {
        SSL_CTX_free(ssl_ctx);
    }
    if (fd >= 0) {
        close(fd);
    }
    if (outcome != FC_ATTEMPT_OK) {
        fc_gui_http_resp_free(out_resp);
    }
    return outcome;
}

FcGuiStatus fc_gui_client_request(const FcGuiServerEntry *target,
                                  const char *method,
                                  const char *path_and_query,
                                  const char *content_type,
                                  const char *if_none_match,
                                  const uint8_t *body,
                                  size_t body_len,
                                  uint32_t timeout_ms,
                                  bool allow_insecure_tls,
                                  FcGuiHttpResp *out_resp,
                                  char *err_buf,
                                  size_t err_cap) {
    if (!target || target->url[0] == '\0' || !method || method[0] == '\0' ||
        !path_and_query || path_and_query[0] != '/' || !out_resp) {
        set_err(err_buf, err_cap, "Invalid HTTP client request arguments");
        return FC_GUI_ERR_INVALID;
    }
    if (has_ctl_or_crlf(method) || has_ctl_or_crlf(path_and_query) ||
        (content_type && has_ctl_or_crlf(content_type)) ||
        (if_none_match && has_ctl_or_crlf(if_none_match)) ||
        has_ctl_or_crlf(target->token)) {
        set_err(err_buf, err_cap, "Control characters rejected in HTTP request parameters");
        return FC_GUI_ERR_INVALID;
    }

    memset(out_resp, 0, sizeof(*out_resp));
    set_err(err_buf, err_cap, "");

    uint32_t eff_timeout = (timeout_ms > 0u) ? timeout_ms : FC_CLIENT_DEFAULT_TIMEOUT_MS;
    uint64_t deadline_ms = monotonic_ms() + (uint64_t)eff_timeout;

    /* Build deduplicated failover candidate list with cached working URL first. */
    const char *candidates[10];
    size_t cand_count = 0u;
    char cached_url[256];
    if (url_cache_get(target, cached_url) && entry_has_url(target, cached_url)) {
        candidates[cand_count++] = cached_url;
    }

    const char *raw_list[9];
    size_t raw_count = 0u;
    raw_list[raw_count++] = target->url;
    for (size_t i = 0u; i < target->alt_count && i < 8u; i++) {
        if (target->alts[i][0] != '\0') {
            raw_list[raw_count++] = target->alts[i];
        }
    }

    for (size_t i = 0u; i < raw_count; i++) {
        bool seen = false;
        for (size_t j = 0u; j < cand_count; j++) {
            if (strcmp(candidates[j], raw_list[i]) == 0) {
                seen = true;
                break;
            }
        }
        if (!seen && cand_count < 10u) {
            candidates[cand_count++] = raw_list[i];
        }
    }

    uint32_t per_connect_ms = (cand_count > 1u) ? FC_CLIENT_FAILOVER_CONNECT_MS : FC_CLIENT_SINGLE_CONNECT_MS;
    if (per_connect_ms > eff_timeout) {
        per_connect_ms = eff_timeout;
    }

    char last_err[FC_GUI_ERR_CAP];
    last_err[0] = '\0';
    bool saw_timeout = false;

    for (size_t i = 0u; i < cand_count; i++) {
        int rem = remaining_ms_until(deadline_ms);
        if (rem <= 0) {
            saw_timeout = true;
            break;
        }
        uint32_t cto = per_connect_ms;
        if ((uint32_t)rem < cto) {
            cto = (uint32_t)rem;
        }
        char attempt_err[FC_GUI_ERR_CAP];
        attempt_err[0] = '\0';

        FcAttemptOutcome oc = execute_single_url_request(
            candidates[i],
            target,
            method,
            path_and_query,
            content_type,
            if_none_match,
            body,
            body_len,
            cto,
            deadline_ms,
            allow_insecure_tls,
            out_resp,
            attempt_err,
            sizeof(attempt_err)
        );
        if (oc == FC_ATTEMPT_OK) {
            url_cache_put(target, candidates[i]);
            return FC_GUI_OK;
        }
        if (attempt_err[0] != '\0') {
            (void)snprintf(last_err, sizeof(last_err), "%s", attempt_err);
        }
        if (oc == FC_ATTEMPT_FATAL_ERR) {
            /* Fail closed immediately on TLS SPKI pin mismatch or protocol errors. */
            set_err(err_buf, err_cap, last_err[0] ? last_err : "HTTP client request failed");
            return FC_GUI_ERR_IO;
        }
        if (oc == FC_ATTEMPT_TIMEOUT) {
            saw_timeout = true;
            set_err(err_buf, err_cap, last_err[0] ? last_err : "HTTP client request timed out");
            return FC_GUI_ERR_TIMEOUT;
        }
        if (oc == FC_ATTEMPT_CONNECT_TIMEOUT) {
            saw_timeout = true;
        }
        /* FC_ATTEMPT_CONNECT_FAIL / CONNECT_TIMEOUT: fail over to next alt endpoint. */
    }

    if (saw_timeout || remaining_ms_until(deadline_ms) <= 0) {
        set_err(err_buf, err_cap, last_err[0] ? last_err : "Connection timed out");
        return FC_GUI_ERR_TIMEOUT;
    }
    set_err(err_buf, err_cap, last_err[0] ? last_err : "Unable to connect to target");
    return FC_GUI_ERR_IO;
}

void fc_gui_http_resp_free(FcGuiHttpResp *resp) {
    if (!resp) {
        return;
    }
    free(resp->body);
    memset(resp, 0, sizeof(*resp));
}
