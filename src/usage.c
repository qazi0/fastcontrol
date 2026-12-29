#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif

#include "types.h"
#include "antigravity_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#ifndef _WIN32
#include <dirent.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <malloc/malloc.h>
#endif

#include <openssl/evp.h>

#ifndef _WIN32
extern char **environ;
#endif

/* --- Constants --- */

#define USAGE_MAX_LINE_BYTES (8u * 1024u * 1024u)
#define USAGE_PREFIX_BYTES 4096u
#define USAGE_READ_CHUNK (256u * 1024u)
#define USAGE_CACHE_TTL_SEC 60
#define USAGE_WAIT_TIMEOUT_SEC 35
#define USAGE_SCAN_THREADS 6
#define USAGE_ROW_FLAG_PROV_MASK 0x03u
#define USAGE_ROW_FLAG_OVERFLOW 0x04u

/* --- Pricing table (exact match to usage_prices.go) --- */

typedef struct UsagePrice {
    const char *model;
    double input;
    double cached;
    double write;
    double write_1h;
    double output;
    int64_t threshold;
    double long_input;
    double long_cached;
    double long_write;
    double long_write_1h;
    double long_output;
} UsagePrice;

static const UsagePrice kUsagePrices[] = {
    {"gpt-6-astra", 10.0, 1.0, 12.5, 0.0, 50.0, 272000, 20.0, 2.0, 25.0, 0.0, 75.0},
    {"gpt-6.1-sol", 2.0, 0.1, 2.5, 0.0, 10.0, 272000, 4.0, 0.2, 5.0, 0.0, 15.0},
    {"gpt-6-sol", 2.0, 0.2, 2.5, 0.0, 10.0, 272000, 4.0, 0.4, 5.0, 0.0, 15.0},
    {"gpt-6-luna", 0.1, 0.01, 0.125, 0.0, 0.5, 272000, 0.2, 0.02, 0.25, 0.0, 0.75},
    {"gpt-5.6-sol", 4.0, 0.4, 5.0, 0.0, 20.0, 272000, 8.0, 0.8, 10.0, 0.0, 30.0},
    {"gpt-5.6-terra", 2.0, 0.2, 2.5, 0.0, 12.0, 272000, 4.0, 0.4, 5.0, 0.0, 18.0},
    {"gpt-5.6-luna", 0.2, 0.02, 0.25, 0.0, 1.2, 272000, 0.4, 0.04, 0.5, 0.0, 1.8},
    {"gpt-5.5", 5.0, 0.5, 5.0, 0.0, 30.0, 272000, 10.0, 1.0, 10.0, 0.0, 45.0},
    {"gpt-5.5-pro", 30.0, 30.0, 30.0, 0.0, 180.0, 272000, 60.0, 60.0, 60.0, 0.0, 270.0},
    {"gpt-5.4", 2.5, 0.25, 2.5, 0.0, 15.0, 272000, 5.0, 0.5, 5.0, 0.0, 22.5},
    {"gpt-5.4-mini", 0.75, 0.075, 0.75, 0.0, 4.5, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"gpt-5.4-nano", 0.2, 0.02, 0.2, 0.0, 1.25, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"gpt-5.3-codex", 1.75, 0.175, 1.75, 0.0, 14.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"gpt-5.2", 1.75, 0.175, 1.75, 0.0, 14.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"gpt-5.2-codex", 1.75, 0.175, 1.75, 0.0, 14.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"gpt-5.1", 1.25, 0.125, 1.25, 0.0, 10.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"gpt-5.1-codex", 1.25, 0.125, 1.25, 0.0, 10.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"gpt-5.1-codex-max", 1.25, 0.125, 1.25, 0.0, 10.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"gpt-5-codex", 1.25, 0.125, 1.25, 0.0, 10.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"gpt-5", 1.25, 0.125, 1.25, 0.0, 10.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-haiku-5-5", 0.1, 0.01, 0.125, 0.2, 0.5, 100000, 0.5, 0.05, 0.625, 1.0, 2.5},
    {"claude-opus-5-5", 4.0, 0.2, 5.0, 8.0, 20.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-sonnet-5-5", 2.0, 0.1, 2.5, 4.0, 10.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-fable-5-1", 10.0, 0.25, 12.5, 20.0, 50.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-fable-5", 10.0, 1.0, 12.5, 20.0, 50.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-mythos-5-1", 10.0, 0.25, 12.5, 20.0, 50.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-mythos-5", 10.0, 1.0, 12.5, 20.0, 50.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-opus-5", 5.0, 0.5, 6.25, 10.0, 25.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-opus-4-8", 5.0, 0.5, 6.25, 10.0, 25.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-opus-4-7", 5.0, 0.5, 6.25, 10.0, 25.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-opus-4-6", 5.0, 0.5, 6.25, 10.0, 25.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-opus-4-5", 5.0, 0.5, 6.25, 10.0, 25.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-sonnet-5", 2.0, 0.2, 2.5, 4.0, 10.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-sonnet-4-6", 3.0, 0.3, 3.75, 6.0, 15.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-sonnet-4-5", 3.0, 0.3, 3.75, 6.0, 15.0, 200000, 6.0, 0.6, 7.5, 12.0, 22.5},
    {"claude-haiku-4-5", 1.0, 0.1, 1.25, 2.0, 5.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
    {"claude-haiku-3-5", 0.8, 0.08, 1.0, 1.6, 4.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0},
};

/* --- Compact zero-pointer row & data structures --- */

typedef struct UsageTokens {
    int64_t input;
    int64_t cached;
    int64_t write;
    int64_t write_1h;
    int64_t output;
    int64_t reasoning;
    int64_t cost_ticks; /* Exact recorded USD cost in 1e-10 USD ticks (Grok usage.json) */
    int64_t requests;   /* Recorded request/modelCall count (0 defaults to 1) */
    bool has_recorded_cost;
} UsageTokens;

typedef struct UsageTs {
    int64_t sec;
    int32_t nsec;
    bool valid;
} UsageTs;

/* Compact 56-byte row with zero heap pointers (slashes warm RSS from 308 MiB to <30 MiB) */
typedef struct UsageRowC {
    uint64_t key_lo;
    uint64_t key_hi;
    int64_t at_ns;
    uint32_t input;
    uint32_t cached;
    uint32_t write;
    uint32_t write_1h;
    uint32_t output;
    uint32_t reasoning;
    uint16_t model_idx;
    uint8_t tier_idx;
    uint8_t flags; /* bits 0..1: provider (0=codex,1=claude,2=antigravity,3=grok), bit 2: overflow index in input */
} UsageRowC;

_Static_assert(sizeof(UsageRowC) == 56, "UsageRowC must remain compact 56 bytes");

typedef struct UsageFileCache {
    char *path;
    int64_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    int64_t min_sec;
    UsageRowC *rows;
    size_t row_count;
    UsageTokens *overflows;
    size_t overflow_count;
    int skipped;
    uint8_t provider;
    bool seen;
} UsageFileCache;

typedef struct UsageWindow {
    char label[96];
    double remaining;
    double used;
    int64_t reset_at;
    int64_t minutes;
} UsageWindow;

typedef struct UsageTotals {
    int64_t tokens;
    int64_t input;
    int64_t cached;
    int64_t writes;
    int64_t output;
    int64_t requests;
    int64_t unpriced;
    double cost;
    int64_t priced;
    bool has_cost;
} UsageTotals;

typedef struct UsageModel {
    char *model;
    UsageTotals totals;
} UsageModel;

typedef struct ProviderUsage {
    const char *provider; /* "codex" or "claude" */
    bool quota_loading;
    bool local_loading;
    int64_t local_at;
    char plan[128];
    UsageWindow *windows;
    size_t window_count;
    size_t window_cap;
    char quota_error[256];
    char quota_source[64];
    int64_t quota_at;
    bool has_credits;
    double credits;
    bool has_reset_credits;
    int64_t reset_credits;
    UsageTotals today;
    UsageTotals days30;
    UsageModel *models;
    size_t model_count;
    char local_error[128];
    int skipped;
} ProviderUsage;

#define USAGE_PROVIDER_COUNT 4u

typedef struct UsageReport {
    bool refreshing;
    char host[256];
    char day[16];
    char zone[32];
    int64_t updated_at;
    ProviderUsage providers[USAGE_PROVIDER_COUNT];
    size_t provider_count;
} UsageReport;

typedef struct UsageQuotaSlot {
    ProviderUsage data;
    bool has_data;
    int64_t at_sec;
    bool running;
} UsageQuotaSlot;

struct UsageManager {
    char home_dir[512];
    char host_name[256];

    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool stopping;

    /* Cached serialized report JSON */
    char *cached_json;
    size_t cached_len;
    int64_t cached_at_sec;
    UsageReport cached_report;
    bool has_cached_report;

    /* Last persisted local cache signature (skip identical SSD writes) */
    uint64_t last_cache_hash;
    size_t last_cache_len;
    bool has_last_cache_sig;

    /* Active full refresh job state */
    bool job_running;
    uint64_t job_seq;

    /* Per-provider quota cache (independent of local scan) */
    UsageQuotaSlot quotas[USAGE_PROVIDER_COUNT];

    /* Active background worker count (for clean destroy) */
    int active_threads;

    /* Interned model & tier string pools (guarded by intern_mu) */
    pthread_mutex_t intern_mu;
    char **model_pool;
    size_t model_pool_len;
    size_t model_pool_cap;
    char **tier_pool;
    size_t tier_pool_len;
    size_t tier_pool_cap;

    /* File cache owned solely by local scan gate (no mutex held across disk I/O) */
    pthread_mutex_t scan_mu;
    pthread_cond_t scan_cv;
    bool scan_busy;
    UsageFileCache *files;
    size_t file_count;
    size_t file_cap;
};

/* --- Small helpers --- */

static char *u_strdup_n(const char *s, size_t n) {
    char *out = (char *)malloc(n + 1);
    if (!out) return NULL;
    if (n > 0) memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

static char *u_strdup(const char *s) {
    if (!s) return u_strdup_n("", 0);
    return u_strdup_n(s, strlen(s));
}

static bool u_is_stopping(UsageManager *um) {
    if (!um) return false;
    pthread_mutex_lock(&um->mu);
    bool s = um->stopping;
    pthread_mutex_unlock(&um->mu);
    return s;
}

static uint64_t u_fnv1a(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* SipHash-2-4-128 for fast, zero-allocation 128-bit row key fingerprinting */
static inline uint64_t u_rotl64(uint64_t x, int b) {
    return (x << b) | (x >> (64 - b));
}

#define U_SIPROUND(v0, v1, v2, v3)     \
    do {                               \
        (v0) += (v1);                  \
        (v1) = u_rotl64((v1), 13);     \
        (v1) ^= (v0);                  \
        (v0) = u_rotl64((v0), 32);     \
        (v2) += (v3);                  \
        (v3) = u_rotl64((v3), 16);     \
        (v3) ^= (v2);                  \
        (v0) += (v3);                  \
        (v3) = u_rotl64((v3), 21);     \
        (v3) ^= (v0);                  \
        (v2) += (v1);                  \
        (v1) = u_rotl64((v1), 17);     \
        (v1) ^= (v2);                  \
        (v2) = u_rotl64((v2), 32);     \
    } while (0)

static void u_siphash128(uint8_t provider, const char *data, size_t len,
                         uint64_t *out_lo, uint64_t *out_hi) {
    uint64_t k0 = 0x736f6d6570736575ULL ^ ((uint64_t)provider * 0x9e3779b97f4a7c15ULL);
    uint64_t k1 = 0x646f72616e646f6dULL ^ ((uint64_t)(provider + 1u) * 0xbf58476d1ce4e5b9ULL);
    uint64_t v0 = 0x736f6d6570736575ULL ^ k0;
    uint64_t v1 = 0x646f72616e646f6dULL ^ k1 ^ 0xeeULL;
    uint64_t v2 = 0x6c7967656e657261ULL ^ k0;
    uint64_t v3 = 0x7465646279746573ULL ^ k1;

    const uint8_t *p = (const uint8_t *)data;
    const uint8_t *end = p + (len & ~(size_t)7u);
    while (p < end) {
        uint64_t m = ((uint64_t)p[0]) | ((uint64_t)p[1] << 8) |
                     ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
                     ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
                     ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
        v3 ^= m;
        U_SIPROUND(v0, v1, v2, v3);
        U_SIPROUND(v0, v1, v2, v3);
        v0 ^= m;
        p += 8;
    }

    uint64_t b = ((uint64_t)len) << 56;
    switch (len & 7u) {
        case 7: b |= ((uint64_t)p[6]) << 48; /* fallthrough */
        case 6: b |= ((uint64_t)p[5]) << 40; /* fallthrough */
        case 5: b |= ((uint64_t)p[4]) << 32; /* fallthrough */
        case 4: b |= ((uint64_t)p[3]) << 24; /* fallthrough */
        case 3: b |= ((uint64_t)p[2]) << 16; /* fallthrough */
        case 2: b |= ((uint64_t)p[1]) << 8;  /* fallthrough */
        case 1: b |= ((uint64_t)p[0]); break;
        default: break;
    }
    v3 ^= b;
    U_SIPROUND(v0, v1, v2, v3);
    U_SIPROUND(v0, v1, v2, v3);
    v0 ^= b;
    v2 ^= 0xeeULL;
    U_SIPROUND(v0, v1, v2, v3);
    U_SIPROUND(v0, v1, v2, v3);
    U_SIPROUND(v0, v1, v2, v3);
    U_SIPROUND(v0, v1, v2, v3);
    *out_lo = v0 ^ v1 ^ v2 ^ v3;
    v1 ^= 0xddULL;
    U_SIPROUND(v0, v1, v2, v3);
    U_SIPROUND(v0, v1, v2, v3);
    U_SIPROUND(v0, v1, v2, v3);
    U_SIPROUND(v0, v1, v2, v3);
    *out_hi = v0 ^ v1 ^ v2 ^ v3;
}

static int64_t u_min64(int64_t a, int64_t b) { return a < b ? a : b; }
static int64_t u_max64(int64_t a, int64_t b) { return a > b ? a : b; }

static int u_ts_cmp(UsageTs a, UsageTs b) {
    if (a.sec != b.sec) return a.sec < b.sec ? -1 : 1;
    if (a.nsec != b.nsec) return a.nsec < b.nsec ? -1 : 1;
    return 0;
}

/* Howard Hinnant lock-free civil date to Unix days */
static int64_t u_days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= (m <= 2u) ? 1 : 0;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m + (m > 2u ? (unsigned)-3 : 9u)) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static bool u_parse_digits(const char *s, size_t count, int *out) {
    int v = 0;
    for (size_t i = 0; i < count; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < '0' || c > '9') return false;
        v = v * 10 + (int)(c - '0');
    }
    *out = v;
    return true;
}

/* Fast lock-free RFC3339Nano parser */
static UsageTs u_parse_rfc3339(const char *s, size_t len) {
    UsageTs ts = {0, 0, false};
    if (!s || len < 20) return ts;
    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
    if (!u_parse_digits(s, 4, &yr) || s[4] != '-' ||
        !u_parse_digits(s + 5, 2, &mo) || s[7] != '-' ||
        !u_parse_digits(s + 8, 2, &dy) ||
        (s[10] != 'T' && s[10] != 't' && s[10] != ' ') ||
        !u_parse_digits(s + 11, 2, &hr) || s[13] != ':' ||
        !u_parse_digits(s + 14, 2, &mn) || s[16] != ':' ||
        !u_parse_digits(s + 17, 2, &sc)) {
        return ts;
    }
    if (mo < 1 || mo > 12 || dy < 1 || dy > 31 || hr > 23 || mn > 59 || sc > 60) {
        return ts;
    }
    size_t pos = 19;
    int32_t nsec = 0;
    if (pos < len && s[pos] == '.') {
        pos++;
        int32_t scale = 100000000;
        while (pos < len && s[pos] >= '0' && s[pos] <= '9') {
            if (scale > 0) {
                nsec += (int32_t)(s[pos] - '0') * scale;
                scale /= 10;
            }
            pos++;
        }
    }
    int64_t tz_off = 0;
    if (pos < len && (s[pos] == 'Z' || s[pos] == 'z')) {
        pos++;
    } else if (pos + 5 <= len && (s[pos] == '+' || s[pos] == '-')) {
        int sign = (s[pos] == '-') ? -1 : 1;
        pos++;
        int tzh = 0, tzm = 0;
        if (!u_parse_digits(s + pos, 2, &tzh)) return ts;
        pos += 2;
        if (pos < len && s[pos] == ':') pos++;
        if (pos + 2 > len || !u_parse_digits(s + pos, 2, &tzm)) return ts;
        tz_off = (int64_t)sign * ((int64_t)tzh * 3600 + (int64_t)tzm * 60);
    } else {
        return ts;
    }
    int64_t days = u_days_from_civil((int64_t)yr, (unsigned)mo, (unsigned)dy);
    ts.sec = days * 86400 + (int64_t)hr * 3600 + (int64_t)mn * 60 + (int64_t)sc - tz_off;
    ts.nsec = nsec;
    ts.valid = true;
    return ts;
}

/* --- Interned model & tier pools --- */

static uint16_t u_intern_model(UsageManager *um, const char *s) {
    if (!s || !s[0]) return 0;
    pthread_mutex_lock(&um->intern_mu);
    for (size_t i = 0; i < um->model_pool_len; i++) {
        if (strcmp(um->model_pool[i], s) == 0) {
            pthread_mutex_unlock(&um->intern_mu);
            return (uint16_t)i;
        }
    }
    if (um->model_pool_len >= 65535u) {
        pthread_mutex_unlock(&um->intern_mu);
        return 0;
    }
    if (um->model_pool_len >= um->model_pool_cap) {
        size_t ncap = um->model_pool_cap ? um->model_pool_cap * 2 : 32;
        char **np = (char **)realloc(um->model_pool, ncap * sizeof(char *));
        if (!np) {
            pthread_mutex_unlock(&um->intern_mu);
            return 0;
        }
        um->model_pool = np;
        um->model_pool_cap = ncap;
    }
    char *dup = u_strdup(s);
    if (!dup) {
        pthread_mutex_unlock(&um->intern_mu);
        return 0;
    }
    uint16_t idx = (uint16_t)um->model_pool_len;
    um->model_pool[um->model_pool_len++] = dup;
    pthread_mutex_unlock(&um->intern_mu);
    return idx;
}

static uint8_t u_intern_tier(UsageManager *um, const char *s) {
    if (!s || !s[0]) return 0;
    pthread_mutex_lock(&um->intern_mu);
    for (size_t i = 0; i < um->tier_pool_len; i++) {
        if (strcmp(um->tier_pool[i], s) == 0) {
            pthread_mutex_unlock(&um->intern_mu);
            return (uint8_t)i;
        }
    }
    if (um->tier_pool_len >= 255u) {
        pthread_mutex_unlock(&um->intern_mu);
        return 0;
    }
    if (um->tier_pool_len >= um->tier_pool_cap) {
        size_t ncap = um->tier_pool_cap ? um->tier_pool_cap * 2 : 16;
        char **np = (char **)realloc(um->tier_pool, ncap * sizeof(char *));
        if (!np) {
            pthread_mutex_unlock(&um->intern_mu);
            return 0;
        }
        um->tier_pool = np;
        um->tier_pool_cap = ncap;
    }
    char *dup = u_strdup(s);
    if (!dup) {
        pthread_mutex_unlock(&um->intern_mu);
        return 0;
    }
    uint8_t idx = (uint8_t)um->tier_pool_len;
    um->tier_pool[um->tier_pool_len++] = dup;
    pthread_mutex_unlock(&um->intern_mu);
    return idx;
}

static const char *u_model_str(UsageManager *um, uint16_t idx) {
    if (idx >= um->model_pool_len) return "";
    return um->model_pool[idx];
}

static const char *u_tier_str(UsageManager *um, uint8_t idx) {
    if (idx >= um->tier_pool_len) return "";
    return um->tier_pool[idx];
}

static void u_file_cache_free(UsageFileCache *fc) {
    free(fc->path);
    free(fc->rows);
    free(fc->overflows);
    memset(fc, 0, sizeof(*fc));
}

static void u_provider_free(ProviderUsage *p) {
    free(p->windows);
    p->windows = NULL;
    p->window_count = 0;
    p->window_cap = 0;
    if (p->models) {
        for (size_t i = 0; i < p->model_count; i++) {
            free(p->models[i].model);
        }
        free(p->models);
    }
    p->models = NULL;
    p->model_count = 0;
}

static void u_provider_copy(ProviderUsage *dst, const ProviderUsage *src) {
    if (dst == src) return;
    u_provider_free(dst);
    *dst = *src;
    dst->windows = NULL;
    dst->window_count = 0;
    dst->window_cap = 0;
    dst->models = NULL;
    dst->model_count = 0;
    if (src->window_count > 0 && src->windows) {
        dst->windows = (UsageWindow *)malloc(src->window_count * sizeof(UsageWindow));
        if (dst->windows) {
            memcpy(dst->windows, src->windows, src->window_count * sizeof(UsageWindow));
            dst->window_count = src->window_count;
            dst->window_cap = src->window_count;
        }
    }
    if (src->model_count > 0 && src->models) {
        dst->models = (UsageModel *)calloc(src->model_count, sizeof(UsageModel));
        if (dst->models) {
            dst->model_count = src->model_count;
            for (size_t i = 0; i < src->model_count; i++) {
                dst->models[i] = src->models[i];
                dst->models[i].model = u_strdup(src->models[i].model);
            }
        }
    }
}

static void u_report_free(UsageReport *r) {
    for (size_t i = 0; i < USAGE_PROVIDER_COUNT; i++) {
        u_provider_free(&r->providers[i]);
    }
}

static void u_report_copy(UsageReport *dst, const UsageReport *src) {
    if (dst == src) return;
    u_report_free(dst);
    *dst = *src;
    memset(dst->providers, 0, sizeof(dst->providers));
    for (size_t i = 0; i < USAGE_PROVIDER_COUNT; i++) {
        u_provider_copy(&dst->providers[i], &src->providers[i]);
    }
}

static void u_provider_add_window(ProviderUsage *p, const UsageWindow *w) {
    if (p->window_count >= p->window_cap) {
        size_t ncap = p->window_cap ? p->window_cap * 2 : 8;
        UsageWindow *nw = (UsageWindow *)realloc(p->windows, ncap * sizeof(UsageWindow));
        if (!nw) return;
        p->windows = nw;
        p->window_cap = ncap;
    }
    p->windows[p->window_count++] = *w;
}

/* --- Pricing logic --- */

static const UsagePrice *u_find_price(const char *model) {
    if (!model || !model[0]) return NULL;
    char norm[128];
    const char *start = model;
    while (*start && isspace((unsigned char)*start)) start++;
    size_t len = strlen(start);
    while (len > 0 && isspace((unsigned char)start[len - 1])) len--;
    if (len == 0 || len >= sizeof(norm)) return NULL;
    for (size_t i = 0; i < len; i++) {
        norm[i] = (char)tolower((unsigned char)start[i]);
    }
    norm[len] = '\0';

    if (len > 9 && norm[len - 9] == '-') {
        bool all_digits = true;
        for (size_t i = len - 8; i < len; i++) {
            if (norm[i] < '0' || norm[i] > '9') {
                all_digits = false;
                break;
            }
        }
        if (all_digits) {
            len -= 9;
            norm[len] = '\0';
        }
    }
    if (strcmp(norm, "gpt-5.6") == 0) {
        snprintf(norm, sizeof(norm), "gpt-5.6-sol");
    }
    size_t count = sizeof(kUsagePrices) / sizeof(kUsagePrices[0]);
    for (size_t i = 0; i < count; i++) {
        if (strcmp(norm, kUsagePrices[i].model) == 0) {
            return &kUsagePrices[i];
        }
    }
    return NULL;
}

static bool u_estimate_cost(uint8_t provider, const char *model, const char *tier,
                            UsageTokens t, double *out_cost) {
    const UsagePrice *price = u_find_price(model);
    if (!price) return false;
    UsagePrice p = *price;
    if (p.threshold > 0 && t.input > p.threshold) {
        p.input = p.long_input;
        p.cached = p.long_cached;
        p.write = p.long_write;
        p.write_1h = p.long_write_1h;
        p.output = p.long_output;
    }
    double mult = 1.0;
    if (provider == 0 && tier && tier[0]) {
        if (strcmp(tier, "fast") == 0 || strcmp(tier, "priority") == 0) {
            mult = 2.0;
        } else if (strcmp(tier, "ultrafast") == 0) {
            mult = 6.0;
        } else if (strcmp(tier, "batch") == 0 || strcmp(tier, "flex") == 0) {
            mult = 0.5;
        }
    }
    int64_t noncached = u_max64(0, t.input - t.cached - t.write);
    int64_t short_writes = u_max64(0, t.write - t.write_1h);
    double total = ((double)noncached * p.input +
                    (double)t.cached * p.cached +
                    (double)short_writes * p.write +
                    (double)t.write_1h * p.write_1h +
                    (double)t.output * p.output) * mult / 1e6;
    *out_cost = total;
    return true;
}

static UsageTokens u_row_tokens(const UsageRowC *r, const UsageTokens *overflows, size_t ov_count) {
    if ((r->flags & USAGE_ROW_FLAG_OVERFLOW) != 0 && overflows && r->input < ov_count) {
        return overflows[r->input];
    }
    UsageTokens t;
    memset(&t, 0, sizeof(t));
    t.input = (int64_t)r->input;
    t.cached = (int64_t)r->cached;
    t.write = (int64_t)r->write;
    t.write_1h = (int64_t)r->write_1h;
    t.output = (int64_t)r->output;
    t.reasoning = (int64_t)r->reasoning;
    return t;
}

static void u_totals_add(UsageTotals *u, uint8_t provider, const char *model,
                         const char *tier, UsageTokens t) {
    int64_t req_inc = (t.requests > 0) ? t.requests : 1;
    u->input += t.input;
    u->cached += t.cached;
    u->writes += t.write;
    u->output += t.output;
    u->tokens += t.input + t.output;
    u->requests += req_inc;
    if (t.has_recorded_cost) {
        u->cost += (double)t.cost_ticks / 1e10;
        u->priced += req_inc;
    } else {
        double cost = 0.0;
        if (u_estimate_cost(provider, model, tier, t, &cost)) {
            u->cost += cost;
            u->priced += req_inc;
        } else {
            u->unpriced += t.input + t.output;
        }
    }
}

static void u_totals_finish(UsageTotals *u) {
    u->has_cost = (u->requests == 0 || u->priced > 0);
}

/* --- yyjson field extraction --- */

static int64_t u_token_int(yyjson_val *obj, const char *key) {
    if (!obj || !yyjson_is_obj(obj)) return 0;
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_num(v)) return 0;
    if (yyjson_is_uint(v)) {
        uint64_t u = yyjson_get_uint(v);
        return (u <= 9000000000000000ULL) ? (int64_t)u : 0;
    }
    if (yyjson_is_sint(v)) {
        int64_t s = yyjson_get_sint(v);
        return (s >= 0 && s <= 9000000000000000LL) ? s : 0;
    }
    double d = yyjson_get_real(v);
    if (isnan(d) || isinf(d) || d < 0.0 || d > 9e15) return 0;
    return (int64_t)d;
}

static const char *u_get_str(yyjson_val *obj, const char *key, size_t *out_len) {
    if (!obj || !yyjson_is_obj(obj)) {
        if (out_len) *out_len = 0;
        return "";
    }
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_str(v)) {
        if (out_len) *out_len = 0;
        return "";
    }
    if (out_len) *out_len = yyjson_get_len(v);
    return yyjson_get_str(v);
}

static bool u_quota_number(yyjson_val *v, double *out) {
    if (!v) return false;
    if (yyjson_is_num(v)) {
        double d = yyjson_get_num(v);
        if (!isnan(d) && !isinf(d)) {
            *out = d;
            return true;
        }
        return false;
    }
    if (yyjson_is_str(v)) {
        const char *s = yyjson_get_str(v);
        if (!s || !s[0]) return false;
        char *endp = NULL;
        double d = strtod(s, &endp);
        if (endp && endp != s && *endp == '\0' && !isnan(d) && !isinf(d)) {
            *out = d;
            return true;
        }
    }
    return false;
}

static UsageTokens u_parse_tokens(yyjson_val *m, uint8_t provider) {
    UsageTokens t = {0};
    if (!m || !yyjson_is_obj(m)) return t;
    t.input = u_token_int(m, "input_tokens");
    t.output = u_token_int(m, "output_tokens");
    t.reasoning = u_token_int(m, "reasoning_output_tokens");
    if (provider == 1) {
        t.cached = u_token_int(m, "cache_read_input_tokens");
        t.write = u_token_int(m, "cache_creation_input_tokens");
        yyjson_val *cc = yyjson_obj_get(m, "cache_creation");
        t.write_1h = u_token_int(cc, "ephemeral_1h_input_tokens");
        t.input += t.cached + t.write;
    } else {
        t.cached = u_token_int(m, "cached_input_tokens");
        if (t.cached == 0) {
            t.cached = u_token_int(m, "cache_read_input_tokens");
        }
        t.write = u_token_int(m, "cache_write_input_tokens");
    }
    t.cached = u_min64(t.cached, t.input);
    t.write = u_min64(t.write, t.input - t.cached);
    t.write_1h = u_min64(t.write_1h, t.write);
    return t;
}

static UsageTokens u_tokens_delta(UsageTokens cur, UsageTokens prev) {
    UsageTokens d = {0};
    d.input = u_max64(0, cur.input - prev.input);
    d.cached = u_max64(0, cur.cached - prev.cached);
    d.write = u_max64(0, cur.write - prev.write);
    d.output = u_max64(0, cur.output - prev.output);
    return d;
}

static bool u_tokens_eq(UsageTokens a, UsageTokens b) {
    return a.input == b.input && a.cached == b.cached &&
           a.write == b.write && a.write_1h == b.write_1h &&
           a.output == b.output && a.reasoning == b.reasoning &&
           a.cost_ticks == b.cost_ticks && a.requests == b.requests &&
           a.has_recorded_cost == b.has_recorded_cost;
}

/* --- Compact per-file streaming parser with parse-time pruning & in-file dedup --- */

typedef struct RowCVec {
    UsageRowC *items;
    size_t len;
    size_t cap;
    UsageTokens *overflows;
    size_t ov_len;
    size_t ov_cap;
    /* In-file dedup hash table storing 1-based index into items */
    uint32_t *dedup_slots;
    size_t dedup_cap;
    size_t dedup_used;
} RowCVec;

static bool u_rowc_dedup_grow(RowCVec *v) {
    size_t ncap = v->dedup_cap ? v->dedup_cap * 2 : 128;
    uint32_t *ns = (uint32_t *)calloc(ncap, sizeof(uint32_t));
    if (!ns) return false;
    size_t mask = ncap - 1;
    for (size_t i = 0; i < v->dedup_cap; i++) {
        uint32_t ref = v->dedup_slots[i];
        if (ref == 0) continue;
        const UsageRowC *r = &v->items[ref - 1];
        size_t idx = (size_t)(r->key_lo & mask);
        while (ns[idx] != 0) idx = (idx + 1) & mask;
        ns[idx] = ref;
    }
    free(v->dedup_slots);
    v->dedup_slots = ns;
    v->dedup_cap = ncap;
    return true;
}

static bool u_pack_tokens(RowCVec *v, UsageTokens t, UsageRowC *r) {
    if (!t.has_recorded_cost && t.requests <= 1 &&
        t.input <= UINT32_MAX && t.cached <= UINT32_MAX && t.write <= UINT32_MAX &&
        t.write_1h <= UINT32_MAX && t.output <= UINT32_MAX && t.reasoning <= UINT32_MAX) {
        r->input = (uint32_t)t.input;
        r->cached = (uint32_t)t.cached;
        r->write = (uint32_t)t.write;
        r->write_1h = (uint32_t)t.write_1h;
        r->output = (uint32_t)t.output;
        r->reasoning = (uint32_t)t.reasoning;
        return true;
    }
    if (v->ov_len >= v->ov_cap) {
        size_t ncap = v->ov_cap ? v->ov_cap * 2 : 8;
        UsageTokens *no = (UsageTokens *)realloc(v->overflows, ncap * sizeof(UsageTokens));
        if (!no) return false;
        v->overflows = no;
        v->ov_cap = ncap;
    }
    r->flags |= USAGE_ROW_FLAG_OVERFLOW;
    r->input = (uint32_t)v->ov_len;
    v->overflows[v->ov_len++] = t;
    return true;
}

static void u_rowc_emit(RowCVec *v, UsageManager *um, uint8_t provider,
                        const char *key, size_t key_len, const char *model,
                        const char *tier, UsageTs at, UsageTokens t,
                        int64_t min_sec, int64_t max_dedup_sec) {
    /* Parse-time pruning: drop rows older than since - 86400 immediately */
    if (!at.valid || at.sec < min_sec) return;
    if (t.input + t.output <= 0) return;

    uint64_t klo = 0, khi = 0;
    u_siphash128(provider, key, key_len, &klo, &khi);
    int64_t at_ns = at.sec * 1000000000LL + (int64_t)at.nsec;

    /* In-file dedup for non-future rows (keeps highest input+output, then newest at_ns) */
    bool do_dedup = (at.sec <= max_dedup_sec);
    if (do_dedup) {
        if ((v->dedup_used + 1) * 10 >= v->dedup_cap * 7) {
            if (!u_rowc_dedup_grow(v)) do_dedup = false;
        }
    }

    if (do_dedup && v->dedup_cap > 0) {
        size_t mask = v->dedup_cap - 1;
        size_t idx = (size_t)(klo & mask);
        while (v->dedup_slots[idx] != 0) {
            UsageRowC *prior = &v->items[v->dedup_slots[idx] - 1];
            if (prior->key_lo == klo && prior->key_hi == khi &&
                (prior->flags & USAGE_ROW_FLAG_PROV_MASK) == (provider & 3u)) {
                UsageTokens pt = u_row_tokens(prior, v->overflows, v->ov_len);
                int64_t cur_tot = t.input + t.output;
                int64_t prev_tot = pt.input + pt.output;
                if (cur_tot > prev_tot || (u_tokens_eq(t, pt) && at_ns > prior->at_ns)) {
                    UsageRowC repl = {0};
                    repl.key_lo = klo;
                    repl.key_hi = khi;
                    repl.at_ns = at_ns;
                    repl.model_idx = u_intern_model(um, model);
                    repl.tier_idx = u_intern_tier(um, tier);
                    repl.flags = (provider & 3u);
                    if (u_pack_tokens(v, t, &repl)) {
                        *prior = repl;
                    }
                }
                return;
            }
            idx = (idx + 1) & mask;
        }
    }

    if (v->len >= v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 32;
        UsageRowC *ni = (UsageRowC *)realloc(v->items, ncap * sizeof(UsageRowC));
        if (!ni) return;
        v->items = ni;
        v->cap = ncap;
    }

    UsageRowC r = {0};
    r.key_lo = klo;
    r.key_hi = khi;
    r.at_ns = at_ns;
    r.model_idx = u_intern_model(um, model);
    r.tier_idx = u_intern_tier(um, tier);
    r.flags = (provider & 3u);
    if (!u_pack_tokens(v, t, &r)) return;

    uint32_t new_ref = (uint32_t)(v->len + 1);
    v->items[v->len++] = r;

    if (do_dedup && v->dedup_cap > 0) {
        size_t mask = v->dedup_cap - 1;
        size_t idx = (size_t)(klo & mask);
        while (v->dedup_slots[idx] != 0) idx = (idx + 1) & mask;
        v->dedup_slots[idx] = new_ref;
        v->dedup_used++;
    }
}

static bool u_fast_skip_line_prefix(const char *p, size_t avail, uint8_t provider) {
    if (provider >= 2 || avail < 24 || p[0] != '{') return false;
    size_t scan = avail < 192 ? avail : 192;

    if (provider == 0) {
        const char *pl = (const char *)memmem(p, scan, "\"payload\"", 9);
        size_t hdr_len = pl ? (size_t)(pl - p) : scan;
        if (memmem(p, hdr_len, "\"type\":\"response_item\"", 22) != NULL) {
            return true;
        }
        if (pl && memmem(p, hdr_len, "\"type\":\"event_msg\"", 18) != NULL) {
            size_t rem = scan - (size_t)(pl - p);
            const char *pt = (const char *)memmem(pl, rem, "\"type\":\"", 8);
            if (pt && (size_t)(p + scan - pt) >= 20) {
                if (memcmp(pt + 8, "token_count\"", 12) != 0) {
                    return true;
                }
            }
        }
        return false;
    }

    if (avail >= 20 && memcmp(p, "{\"type\":\"", 9) == 0) {
        if (memcmp(p + 9, "assistant\"", 10) != 0) {
            return true;
        }
    }
    return false;
}

static bool u_line_may_match(const char *line, size_t len, uint8_t provider) {
    if (len < 16) return false;
    if (provider == 3) {
        return memmem(line, len, "\"turn_completed\"", 16) != NULL &&
               memmem(line, len, "\"usage\"", 7) != NULL;
    }
    if (provider == 2) {
        return memmem(line, len, "\"input_tokens\"", 14) != NULL;
    }
    if (provider == 1) {
        return memmem(line, len, "\"usage\"", 7) != NULL;
    }
    if (memmem(line, len, "token_usage_record", 18) != NULL) return true;
    if (memmem(line, len, "token_count", 11) != NULL) return true;
    if (memmem(line, len, "turn_context", 12) != NULL) return true;
    if (memmem(line, len, "session_meta", 12) != NULL) return true;
    return false;
}

/* --- Direct mmap/munmap scratch arenas (zero macOS libmalloc magazine retention) --- */

static void *u_mmap_alloc(size_t sz) {
    if (sz == 0) sz = 4096u;
#ifdef _WIN32
    return VirtualAlloc(NULL, sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return (p == MAP_FAILED) ? NULL : p;
#endif
}

static void u_mmap_free(void *p, size_t sz) {
    if (!p) return;
#ifdef _WIN32
    (void)sz;
    (void)VirtualFree(p, 0, MEM_RELEASE);
#else
    if (sz == 0) sz = 4096u;
    (void)munmap(p, sz);
#endif
}

typedef struct UMmapLineBuf {
    char *data;
    size_t len;
    size_t cap;
} UMmapLineBuf;

static void u_linebuf_free(UMmapLineBuf *lb) {
    if (lb->data) {
        u_mmap_free(lb->data, lb->cap);
        lb->data = NULL;
    }
    lb->len = 0;
    lb->cap = 0;
}

static void u_linebuf_reset(UMmapLineBuf *lb) {
    lb->len = 0;
    if (lb->data && lb->cap > 512u * 1024u) {
        u_mmap_free(lb->data, lb->cap);
        lb->data = NULL;
        lb->cap = 0;
    }
}

static bool u_linebuf_append(UMmapLineBuf *lb, const char *src, size_t n) {
    if (n == 0) return true;
    size_t need = lb->len + n + 1u;
    if (need > lb->cap) {
        size_t ncap = lb->cap ? lb->cap * 2u : (256u * 1024u);
        while (ncap < need) ncap *= 2u;
        char *nd = (char *)u_mmap_alloc(ncap);
        if (!nd) return false;
        if (lb->len > 0 && lb->data) memcpy(nd, lb->data, lb->len);
        if (lb->data) u_mmap_free(lb->data, lb->cap);
        lb->data = nd;
        lb->cap = ncap;
    }
    memcpy(lb->data + lb->len, src, n);
    lb->len += n;
    lb->data[lb->len] = '\0';
    return true;
}

static void *u_yy_mmap_malloc(void *ctx, size_t size) {
    (void)ctx;
    size_t total = size + 16u;
    if (total < size) return NULL;
    uint8_t *raw = (uint8_t *)u_mmap_alloc(total);
    if (!raw) return NULL;
    memcpy(raw, &total, sizeof(total));
    return raw + 16u;
}

static void *u_yy_mmap_realloc(void *ctx, void *ptr, size_t old_size, size_t size) {
    (void)ctx;
    if (!ptr) return u_yy_mmap_malloc(ctx, size);
    void *np = u_yy_mmap_malloc(ctx, size);
    if (!np) return NULL;
    size_t copy_n = old_size < size ? old_size : size;
    if (copy_n > 0) memcpy(np, ptr, copy_n);
    uint8_t *old_raw = (uint8_t *)ptr - 16u;
    size_t old_total = 0;
    memcpy(&old_total, old_raw, sizeof(old_total));
    u_mmap_free(old_raw, old_total);
    return np;
}

static void u_yy_mmap_free(void *ctx, void *ptr) {
    (void)ctx;
    if (!ptr) return;
    uint8_t *raw = (uint8_t *)ptr - 16u;
    size_t total = 0;
    memcpy(&total, raw, sizeof(total));
    u_mmap_free(raw, total);
}

typedef struct UWorkerScratch {
    char *read_buf;
    UMmapLineBuf line_buf;
    void *json_pool;
    size_t json_pool_sz;
    yyjson_alc mmap_alc;
} UWorkerScratch;

static bool u_worker_scratch_init(UWorkerScratch *sc) {
    memset(sc, 0, sizeof(*sc));
    sc->read_buf = (char *)u_mmap_alloc(USAGE_READ_CHUNK);
    sc->json_pool_sz = 256u * 1024u;
    sc->json_pool = u_mmap_alloc(sc->json_pool_sz);
    sc->mmap_alc.malloc = u_yy_mmap_malloc;
    sc->mmap_alc.realloc = u_yy_mmap_realloc;
    sc->mmap_alc.free = u_yy_mmap_free;
    sc->mmap_alc.ctx = NULL;
    if (!sc->read_buf || !sc->json_pool) {
        u_mmap_free(sc->read_buf, USAGE_READ_CHUNK);
        u_mmap_free(sc->json_pool, sc->json_pool_sz);
        memset(sc, 0, sizeof(*sc));
        return false;
    }
    return true;
}

static void u_worker_scratch_free(UWorkerScratch *sc) {
    u_mmap_free(sc->read_buf, USAGE_READ_CHUNK);
    u_linebuf_free(&sc->line_buf);
    u_mmap_free(sc->json_pool, sc->json_pool_sz);
    memset(sc, 0, sizeof(*sc));
}

typedef struct ParseState {
    UsageManager *um;
    UWorkerScratch *scratch;
    uint8_t provider;
    int64_t min_sec;
    int64_t max_dedup_sec;
    char session[256];
    char basename_str[256];
    char model[160];
    char tier[64];
    UsageTokens previous;
    bool have_previous;
    UsageTokens latest_modern;
    UsageTs latest_modern_at;
    bool modern_pending;
    UsageTs fork_at;
    RowCVec rows;
    int skipped;
} ParseState;

static UsageTokens u_parse_grok_usage_fields(yyjson_val *obj) {
    UsageTokens t;
    memset(&t, 0, sizeof(t));
    if (!obj || !yyjson_is_obj(obj)) return t;
    t.input = u_token_int(obj, "inputTokens");
    if (t.input == 0) t.input = u_token_int(obj, "input_tokens");
    t.output = u_token_int(obj, "outputTokens");
    if (t.output == 0) t.output = u_token_int(obj, "output_tokens");
    t.cached = u_token_int(obj, "cachedReadTokens");
    if (t.cached == 0) t.cached = u_token_int(obj, "cached_read_tokens");
    t.write = u_token_int(obj, "cacheCreationTokens");
    if (t.write == 0) t.write = u_token_int(obj, "cache_creation_tokens");
    t.reasoning = u_token_int(obj, "reasoningTokens");
    if (t.reasoning == 0) t.reasoning = u_token_int(obj, "reasoning_tokens");
    t.cached = u_min64(t.cached, t.input);
    t.write = u_min64(t.write, t.input - t.cached);
    t.requests = u_token_int(obj, "modelCalls");
    if (t.requests <= 0) t.requests = u_token_int(obj, "model_calls");
    if (t.requests <= 0) t.requests = 1;
    const char *cost_key = "costUsdTicks";
    yyjson_val *cv = yyjson_obj_get(obj, cost_key);
    if (!cv || !yyjson_is_num(cv)) {
        cost_key = "cost_usd_ticks";
        cv = yyjson_obj_get(obj, cost_key);
    }
    if (cv && yyjson_is_num(cv)) {
        t.has_recorded_cost = true;
        t.cost_ticks = u_token_int(obj, cost_key);
    }
    return t;
}

static void u_grok_emit_usage_obj(RowCVec *rows, UsageManager *um, const char *key_prefix,
                                  yyjson_val *uobj, UsageTs at, int64_t min_sec,
                                  int64_t max_dedup_sec) {
    if (!uobj || !yyjson_is_obj(uobj) || !at.valid || at.sec < min_sec) return;
    const char *primary_model = u_get_str(uobj, "primaryModelId", NULL);
    if (!primary_model[0]) primary_model = u_get_str(uobj, "model", NULL);

    yyjson_val *mu = yyjson_obj_get(uobj, "modelUsage");
    if (mu && yyjson_is_obj(mu) && yyjson_obj_size(mu) > 0u) {
        size_t idx = 0u, max_i = 0u;
        yyjson_val *mk = NULL, *mv = NULL;
        yyjson_obj_foreach(mu, idx, max_i, mk, mv) {
            if (!yyjson_is_str(mk) || !yyjson_is_obj(mv)) continue;
            const char *mname = yyjson_get_str(mk);
            if (!mname || !mname[0]) mname = primary_model;
            UsageTokens t = u_parse_grok_usage_fields(mv);
            if (t.input + t.output <= 0) continue;
            char key_buf[512];
            int klen = snprintf(key_buf, sizeof(key_buf), "grok:%s:%s", key_prefix, mname);
            if (klen > 0) {
                size_t kl = (size_t)klen >= sizeof(key_buf) ? sizeof(key_buf) - 1u : (size_t)klen;
                u_rowc_emit(rows, um, 3, key_buf, kl, mname, "", at, t, min_sec, max_dedup_sec);
            }
        }
        return;
    }

    UsageTokens t = u_parse_grok_usage_fields(uobj);
    if (t.input + t.output <= 0) return;
    char key_buf[512];
    int klen = snprintf(key_buf, sizeof(key_buf), "grok:%s:%s", key_prefix, primary_model);
    if (klen > 0) {
        size_t kl = (size_t)klen >= sizeof(key_buf) ? sizeof(key_buf) - 1u : (size_t)klen;
        u_rowc_emit(rows, um, 3, key_buf, kl, primary_model, "", at, t, min_sec, max_dedup_sec);
    }
}

static bool u_parse_grok_usage_json(UsageManager *um, const char *path,
                                    int64_t min_sec, int64_t max_dedup_sec,
                                    UsageRowC **out_rows, size_t *out_count,
                                    UsageTokens **out_overflows, size_t *out_ov_count,
                                    int *out_skipped) {
    *out_rows = NULL;
    *out_count = 0;
    *out_overflows = NULL;
    *out_ov_count = 0;
    *out_skipped = 0;

    uint8_t *data = NULL;
    size_t len = 0;
    if (!read_file_bounded(path, 8u * 1024u * 1024u, &data, &len)) {
        return false;
    }
    yyjson_doc *doc = yyjson_read((const char *)data, len, 0);
    free(data);
    if (!doc) return true;

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return true;
    }

    RowCVec rows;
    memset(&rows, 0, sizeof(rows));

    char sid_fallback[256] = {0};
    const char *sid = u_get_str(root, "sessionId", NULL);
    if (!sid[0]) {
        const char *slash = strrchr(path, '/');
        if (slash && slash > path) {
            const char *prev = slash - 1;
            while (prev > path && *prev != '/') prev--;
            if (*prev == '/') prev++;
            size_t slen = (size_t)(slash - prev);
            if (slen > 0u && slen < sizeof(sid_fallback)) {
                memcpy(sid_fallback, prev, slen);
                sid_fallback[slen] = '\0';
                sid = sid_fallback;
            }
        }
    }

    size_t ua_len = 0;
    const char *ua_str = u_get_str(root, "updatedAt", &ua_len);
    UsageTs updated_at = u_parse_rfc3339(ua_str, ua_len);

    yyjson_val *turns = yyjson_obj_get(root, "turns");
    if (turns && yyjson_is_arr(turns) && yyjson_arr_size(turns) > 0u) {
        size_t ti = 0u, tmax = 0u;
        yyjson_val *tv = NULL;
        yyjson_arr_foreach(turns, ti, tmax, tv) {
            if (!yyjson_is_obj(tv)) continue;
            int64_t tnum = u_token_int(tv, "turnNumber");
            if (tnum <= 0) tnum = (int64_t)(ti + 1u);
            size_t ea_len = 0;
            const char *ea_str = u_get_str(tv, "endedAt", &ea_len);
            UsageTs at = u_parse_rfc3339(ea_str, ea_len);
            if (!at.valid) at = updated_at;
            char kp[320];
            snprintf(kp, sizeof(kp), "%s:t%" PRId64, sid, tnum);
            u_grok_emit_usage_obj(&rows, um, kp, tv, at, min_sec, max_dedup_sec);
        }
    } else {
        yyjson_val *sess = yyjson_obj_get(root, "session");
        if (sess && yyjson_is_obj(sess) && updated_at.valid) {
            char kp[320];
            snprintf(kp, sizeof(kp), "%s:session", sid);
            u_grok_emit_usage_obj(&rows, um, kp, sess, updated_at, min_sec, max_dedup_sec);
        }
    }

    yyjson_doc_free(doc);
    free(rows.dedup_slots);

    if (rows.len == 0) {
        free(rows.items);
        rows.items = NULL;
    } else if (rows.len < rows.cap) {
        UsageRowC *shrunk = (UsageRowC *)realloc(rows.items, rows.len * sizeof(UsageRowC));
        if (shrunk) rows.items = shrunk;
    }
    if (rows.ov_len == 0) {
        free(rows.overflows);
        rows.overflows = NULL;
    } else if (rows.ov_len < rows.ov_cap) {
        UsageTokens *ov_s = (UsageTokens *)realloc(rows.overflows, rows.ov_len * sizeof(UsageTokens));
        if (ov_s) rows.overflows = ov_s;
    }

    *out_rows = rows.items;
    *out_count = rows.len;
    *out_overflows = rows.overflows;
    *out_ov_count = rows.ov_len;
    return true;
}

static void u_process_line(ParseState *st, const char *line, size_t len) {
    if (!u_line_may_match(line, len, st->provider)) return;

    yyjson_doc *doc = NULL;
    if (st->scratch && st->scratch->json_pool && len <= 24u * 1024u) {
        yyjson_alc pool_alc;
        if (yyjson_alc_pool_init(&pool_alc, st->scratch->json_pool, st->scratch->json_pool_sz)) {
            doc = yyjson_read_opts((char *)(uintptr_t)line, len, 0, &pool_alc, NULL);
        }
    }
    if (!doc && st->scratch) {
        doc = yyjson_read_opts((char *)(uintptr_t)line, len, 0, &st->scratch->mmap_alc, NULL);
    }
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }

    if (st->provider == 3) {
        yyjson_val *params = yyjson_obj_get(root, "params");
        yyjson_val *upd = yyjson_is_obj(params) ? yyjson_obj_get(params, "update") : NULL;
        const char *su = u_get_str(upd, "sessionUpdate", NULL);
        if (strcmp(su, "turn_completed") == 0) {
            yyjson_val *uobj = yyjson_obj_get(upd, "usage");
            UsageTs gat = {0, 0, false};
            int64_t ts_us = u_token_int(root, "timestamp_us");
            if (ts_us > 0) {
                gat.sec = ts_us / 1000000LL;
                gat.nsec = (int32_t)((ts_us % 1000000LL) * 1000LL);
                gat.valid = true;
            } else {
                int64_t ts_s = u_token_int(root, "timestamp");
                if (ts_s > 0) {
                    gat.sec = ts_s;
                    gat.nsec = 0;
                    gat.valid = true;
                }
            }
            if (uobj && yyjson_is_obj(uobj) && gat.valid && gat.sec >= st->min_sec) {
                const char *sid = u_get_str(params, "sessionId", NULL);
                if (!sid[0]) sid = st->session;
                const char *pid = u_get_str(upd, "prompt_id", NULL);
                char kp[384];
                if (pid[0]) {
                    snprintf(kp, sizeof(kp), "%s:p%s", sid, pid);
                } else {
                    snprintf(kp, sizeof(kp), "%s:ts%" PRId64, sid, gat.sec);
                }
                u_grok_emit_usage_obj(&st->rows, st->um, kp, uobj, gat,
                                      st->min_sec, st->max_dedup_sec);
            }
        }
        yyjson_doc_free(doc);
        return;
    }

    size_t type_len = 0;
    const char *rtype = u_get_str(root, "type", &type_len);
    if (st->provider == 2) {
        size_t ca_len = 0;
        const char *ca_str = u_get_str(root, "created_at", &ca_len);
        UsageTs ag_at = u_parse_rfc3339(ca_str, ca_len);
        if (ag_at.valid && ag_at.sec >= st->min_sec) {
            int64_t in_tok = u_token_int(root, "input_tokens");
            int64_t cr_tok = u_token_int(root, "cache_read_tokens");
            int64_t out_tok = u_token_int(root, "output_tokens");
            UsageTokens t = {0};
            t.cached = cr_tok > 0 ? cr_tok : 0;
            t.input = (in_tok > 0 ? in_tok : 0) + t.cached;
            t.output = out_tok > 0 ? out_tok : 0;
            if (t.input + t.output > 0) {
                int64_t sidx = u_token_int(root, "step_index");
                char key_buf[512];
                int klen = snprintf(key_buf, sizeof(key_buf), "agy:%s:%" PRId64 ":%s",
                                    st->session, sidx, ca_str);
                if (klen > 0) {
                    size_t kl = (size_t)klen >= sizeof(key_buf) ? sizeof(key_buf) - 1 : (size_t)klen;
                    u_rowc_emit(&st->rows, st->um, 2, key_buf, kl,
                                u_get_str(root, "model", NULL), "",
                                ag_at, t, st->min_sec, st->max_dedup_sec);
                }
            }
        }
        yyjson_doc_free(doc);
        return;
    }

    size_t ts_len = 0;
    const char *ts_str = u_get_str(root, "timestamp", &ts_len);
    UsageTs at = u_parse_rfc3339(ts_str, ts_len);

    if (st->provider == 1) {
        if (type_len == 9 && memcmp(rtype, "assistant", 9) == 0 && at.valid && at.sec >= st->min_sec) {
            yyjson_val *msg = yyjson_obj_get(root, "message");
            if (msg && yyjson_is_obj(msg)) {
                yyjson_val *usage = yyjson_obj_get(msg, "usage");
                if (usage && yyjson_is_obj(usage) && yyjson_obj_size(usage) > 0) {
                    UsageTokens t = u_parse_tokens(usage, 1);
                    if (t.input + t.output > 0) {
                        const char *mid = u_get_str(msg, "id", NULL);
                        const char *sess_id = u_get_str(root, "sessionId", NULL);
                        const char *req_id = u_get_str(root, "requestId", NULL);
                        const char *uuid_s = u_get_str(root, "uuid", NULL);
                        char key_buf[512];
                        int klen = 0;
                        if (mid[0] != '\0') {
                            klen = snprintf(key_buf, sizeof(key_buf), "message:%s:%s:%s", sess_id, mid, req_id);
                        } else {
                            klen = snprintf(key_buf, sizeof(key_buf), "row:%s:%s:%s", st->session, uuid_s, ts_str);
                        }
                        if (klen > 0) {
                            size_t kl = (size_t)klen >= sizeof(key_buf) ? sizeof(key_buf) - 1 : (size_t)klen;
                            u_rowc_emit(&st->rows, st->um, 1, key_buf, kl,
                                        u_get_str(msg, "model", NULL),
                                        u_get_str(usage, "service_tier", NULL),
                                        at, t, st->min_sec, st->max_dedup_sec);
                        }
                    }
                }
            }
        }
        yyjson_doc_free(doc);
        return;
    }

    /* Codex */
    yyjson_val *p = yyjson_obj_get(root, "payload");
    if (type_len == 12 && memcmp(rtype, "session_meta", 12) == 0) {
        const char *id = u_get_str(p, "id", NULL);
        if (id[0] != '\0' && strcmp(st->session, st->basename_str) == 0) {
            snprintf(st->session, sizeof(st->session), "%s", id);
            const char *parent = u_get_str(p, "forked_from_id", NULL);
            if (parent[0] != '\0') {
                size_t fts_len = 0;
                const char *fts = u_get_str(p, "timestamp", &fts_len);
                st->fork_at = u_parse_rfc3339(fts, fts_len);
            }
        }
    } else if (type_len == 12 && memcmp(rtype, "turn_context", 12) == 0) {
        const char *val = u_get_str(p, "model", NULL);
        if (val[0] != '\0') {
            snprintf(st->model, sizeof(st->model), "%s", val);
        }
        const char *tier = u_get_str(p, "service_tier", NULL);
        snprintf(st->tier, sizeof(st->tier), "%s", tier);
    } else if (type_len == 18 && memcmp(rtype, "token_usage_record", 18) == 0) {
        yyjson_val *usage = p ? yyjson_obj_get(p, "usage") : NULL;
        UsageTokens t = u_parse_tokens(usage, 0);
        const char *resp_id = u_get_str(p, "response_id", NULL);
        char key_buf[512];
        int klen = 0;
        if (resp_id[0] != '\0') {
            klen = snprintf(key_buf, sizeof(key_buf), "response:%s", resp_id);
        } else {
            klen = snprintf(key_buf, sizeof(key_buf), "response:%s:%s:%" PRId64,
                            st->session, ts_str, t.input + t.output);
        }
        const char *mname = u_get_str(p, "model", NULL);
        if (mname[0] == '\0') mname = st->model;
        if (at.valid && at.sec >= st->min_sec && t.input + t.output > 0 && klen > 0) {
            size_t kl = (size_t)klen >= sizeof(key_buf) ? sizeof(key_buf) - 1 : (size_t)klen;
            u_rowc_emit(&st->rows, st->um, 0, key_buf, kl, mname, st->tier,
                        at, t, st->min_sec, st->max_dedup_sec);
        }
        st->latest_modern = t;
        st->latest_modern_at = at;
        st->modern_pending = true;
    } else if (type_len == 9 && memcmp(rtype, "event_msg", 9) == 0) {
        const char *pt = u_get_str(p, "type", NULL);
        if (strcmp(pt, "token_count") == 0) {
            yyjson_val *info = p ? yyjson_obj_get(p, "info") : NULL;
            yyjson_val *total = (info && yyjson_is_obj(info)) ? yyjson_obj_get(info, "total_token_usage") : NULL;
            yyjson_val *last = (info && yyjson_is_obj(info)) ? yyjson_obj_get(info, "last_token_usage") : NULL;
            UsageTokens last_tok = u_parse_tokens(last, 0);
            UsageTokens t = last_tok;
            bool has_total = (total && yyjson_is_obj(total) && yyjson_obj_size(total) > 0);
            bool has_last = (last && yyjson_is_obj(last) && yyjson_obj_size(last) > 0);
            if (has_total) {
                UsageTokens current = u_parse_tokens(total, 0);
                if (st->have_previous &&
                    current.input == st->previous.input &&
                    current.output == st->previous.output &&
                    current.cached == st->previous.cached &&
                    current.write == st->previous.write) {
                    memset(&t, 0, sizeof(t));
                } else if (!has_last) {
                    if (st->have_previous &&
                        current.input >= st->previous.input &&
                        current.output >= st->previous.output) {
                        t = u_tokens_delta(current, st->previous);
                    } else {
                        t = current;
                    }
                }
                st->previous = current;
                st->have_previous = true;
            }
            if (st->modern_pending && u_tokens_eq(last_tok, st->latest_modern) &&
                at.valid && st->latest_modern_at.valid &&
                u_ts_cmp(at, st->latest_modern_at) >= 0) {
                int64_t diff_sec = at.sec - st->latest_modern_at.sec;
                if (diff_sec < 120 || (diff_sec == 120 && at.nsec <= st->latest_modern_at.nsec)) {
                    memset(&t, 0, sizeof(t));
                    st->modern_pending = false;
                }
            }
            bool after_fork = (!st->fork_at.valid || u_ts_cmp(at, st->fork_at) >= 0);
            if (at.valid && at.sec >= st->min_sec && after_fork && t.input + t.output > 0) {
                char key_buf[256];
                int klen = snprintf(key_buf, sizeof(key_buf),
                                    "legacy:%s:%" PRId64 ":%" PRId64 ":%" PRId64 ":%" PRId64,
                                    ts_str, t.input, t.cached, t.write, t.output);
                if (klen > 0) {
                    size_t kl = (size_t)klen >= sizeof(key_buf) ? sizeof(key_buf) - 1 : (size_t)klen;
                    u_rowc_emit(&st->rows, st->um, 0, key_buf, kl, st->model, st->tier,
                                at, t, st->min_sec, st->max_dedup_sec);
                }
            }
        }
    }

    yyjson_doc_free(doc);
}

static bool u_parse_file(UsageManager *um, const char *path, uint8_t provider,
                         int64_t min_sec, int64_t max_dedup_sec,
                         UsageRowC **out_rows, size_t *out_count,
                         UsageTokens **out_overflows, size_t *out_ov_count,
                         int *out_skipped, UWorkerScratch *scratch) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (provider == 3 && strcmp(base, "usage.json") == 0) {
        return u_parse_grok_usage_json(um, path, min_sec, max_dedup_sec,
                                       out_rows, out_count,
                                       out_overflows, out_ov_count, out_skipped);
    }

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
#ifdef F_RDAHEAD
    (void)fcntl(fd, F_RDAHEAD, 1);
#endif

    char *read_buf = scratch->read_buf;
    UMmapLineBuf *line_buf = &scratch->line_buf;

    ParseState st;
    memset(&st, 0, sizeof(st));
    st.um = um;
    st.scratch = scratch;
    st.provider = provider;
    st.min_sec = min_sec;
    st.max_dedup_sec = max_dedup_sec;
    snprintf(st.basename_str, sizeof(st.basename_str), "%s", base);
    snprintf(st.session, sizeof(st.session), "%s", base);
    if (provider == 2) {
        const char *bp = strstr(path, "/brain/");
        if (bp) {
            bp += 7;
            const char *sl = strchr(bp, '/');
            size_t clen = sl ? (size_t)(sl - bp) : strlen(bp);
            if (clen > 0 && clen < sizeof(st.session)) {
                memcpy(st.session, bp, clen);
                st.session[clen] = '\0';
            }
        }
    } else if (provider == 3) {
        const char *slash = strrchr(path, '/');
        if (slash && slash > path) {
            const char *prev = slash - 1;
            while (prev > path && *prev != '/') prev--;
            if (*prev == '/') prev++;
            size_t clen = (size_t)(slash - prev);
            if (clen > 0 && clen < sizeof(st.session)) {
                memcpy(st.session, prev, clen);
                st.session[clen] = '\0';
            }
        }
    }

    u_linebuf_reset(line_buf);
    bool skipping_line = false;
    bool oversized = false;
    char prefix[USAGE_PREFIX_BYTES];
    size_t prefix_len = 0;
    unsigned chunk_ticks = 0;

    for (;;) {
        if ((++chunk_ticks & 63u) == 0u && u_is_stopping(um)) {
            close(fd);
            free(st.rows.dedup_slots);
            free(st.rows.items);
            free(st.rows.overflows);
            u_linebuf_reset(line_buf);
            return false;
        }
        ssize_t n = read(fd, read_buf, USAGE_READ_CHUNK);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            free(st.rows.dedup_slots);
            free(st.rows.items);
            free(st.rows.overflows);
            u_linebuf_reset(line_buf);
            return false;
        }
        if (n == 0) break;

        size_t pos = 0;
        size_t total = (size_t)n;
        while (pos < total) {
            const char *chunk = read_buf + pos;
            size_t rem = total - pos;
            const char *nl = (const char *)memchr(chunk, '\n', rem);
            size_t seg_len = nl ? (size_t)(nl - chunk) : rem;

            if (skipping_line) {
                if (nl) {
                    skipping_line = false;
                    oversized = false;
                    prefix_len = 0;
                    u_linebuf_reset(line_buf);
                    pos += seg_len + 1;
                } else {
                    pos = total;
                }
                continue;
            }

            if (line_buf->len == 0 && !oversized) {
                if (nl) {
                    if (!u_fast_skip_line_prefix(chunk, seg_len, provider)) {
                        u_process_line(&st, chunk, seg_len);
                    }
                    pos += seg_len + 1;
                    continue;
                }
                if (seg_len >= 64 && u_fast_skip_line_prefix(chunk, seg_len, provider)) {
                    skipping_line = true;
                    pos = total;
                    continue;
                }
            }

            if (prefix_len < USAGE_PREFIX_BYTES) {
                size_t take = USAGE_PREFIX_BYTES - prefix_len;
                if (seg_len < take) take = seg_len;
                memcpy(prefix + prefix_len, chunk, take);
                prefix_len += take;
            }

            if (!oversized) {
                if (line_buf->len + seg_len > USAGE_MAX_LINE_BYTES) {
                    oversized = true;
                    u_linebuf_reset(line_buf);
                } else if (!u_linebuf_append(line_buf, chunk, seg_len)) {
                    oversized = true;
                    u_linebuf_reset(line_buf);
                }
            }

            if (nl) {
                if (oversized) {
                    const char *k1 = (provider == 3) ? "\"turn_completed\""
                                   : ((provider == 1) ? "\"type\":\"assistant\"" : "\"type\":\"token_usage_record\"");
                    const char *k2 = (provider == 3) ? "\"sessionUpdate\": \"turn_completed\""
                                   : ((provider == 1) ? "\"type\": \"assistant\"" : "\"type\": \"token_usage_record\"");
                    if (memmem(prefix, prefix_len, k1, strlen(k1)) != NULL ||
                        memmem(prefix, prefix_len, k2, strlen(k2)) != NULL) {
                        st.skipped++;
                    }
                } else if (line_buf->len > 0) {
                    if (!u_fast_skip_line_prefix(line_buf->data, line_buf->len, provider)) {
                        u_process_line(&st, line_buf->data, line_buf->len);
                    }
                }
                u_linebuf_reset(line_buf);
                oversized = false;
                prefix_len = 0;
                pos += seg_len + 1;
            } else {
                pos = total;
            }
        }
    }

    if (!skipping_line) {
        if (oversized) {
            const char *k1 = (provider == 3) ? "\"turn_completed\""
                           : ((provider == 1) ? "\"type\":\"assistant\"" : "\"type\":\"token_usage_record\"");
            const char *k2 = (provider == 3) ? "\"sessionUpdate\": \"turn_completed\""
                           : ((provider == 1) ? "\"type\": \"assistant\"" : "\"type\": \"token_usage_record\"");
            if (memmem(prefix, prefix_len, k1, strlen(k1)) != NULL ||
                memmem(prefix, prefix_len, k2, strlen(k2)) != NULL) {
                st.skipped++;
            }
        } else if (line_buf->len > 0) {
            if (!u_fast_skip_line_prefix(line_buf->data, line_buf->len, provider)) {
                u_process_line(&st, line_buf->data, line_buf->len);
            }
        }
    }
    u_linebuf_reset(line_buf);

    close(fd);
    free(st.rows.dedup_slots);

    /* Shrink-to-fit to eliminate vector doubling slack */
    if (st.rows.len == 0) {
        free(st.rows.items);
        st.rows.items = NULL;
    } else if (st.rows.len < st.rows.cap) {
        UsageRowC *shrunk = (UsageRowC *)realloc(st.rows.items, st.rows.len * sizeof(UsageRowC));
        if (shrunk) st.rows.items = shrunk;
    }
    if (st.rows.ov_len == 0) {
        free(st.rows.overflows);
        st.rows.overflows = NULL;
    } else if (st.rows.ov_len < st.rows.ov_cap) {
        UsageTokens *ov_s = (UsageTokens *)realloc(st.rows.overflows, st.rows.ov_len * sizeof(UsageTokens));
        if (ov_s) st.rows.overflows = ov_s;
    }

    *out_rows = st.rows.items;
    *out_count = st.rows.len;
    *out_overflows = st.rows.overflows;
    *out_ov_count = st.rows.ov_len;
    *out_skipped = st.skipped;
    return true;
}

/* --- File discovery & parallel scan --- */

typedef struct ScanCandidate {
    char *path;
    int64_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    uint8_t provider;
    bool needs_parse;
    UsageRowC *parsed_rows;
    size_t parsed_count;
    UsageTokens *parsed_overflows;
    size_t parsed_ov_count;
    int parsed_skipped;
    bool parse_ok;
} ScanCandidate;

typedef struct CandVec {
    ScanCandidate *items;
    size_t len;
    size_t cap;
    bool had_error[USAGE_PROVIDER_COUNT];
} CandVec;

static void u_candvec_push(CandVec *v, const char *path, int64_t size,
                           int64_t mtime_sec, int64_t mtime_nsec, uint8_t provider) {
    if (v->len >= v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 256;
        ScanCandidate *ni = (ScanCandidate *)realloc(v->items, ncap * sizeof(ScanCandidate));
        if (!ni) return;
        v->items = ni;
        v->cap = ncap;
    }
    ScanCandidate c;
    memset(&c, 0, sizeof(c));
    c.path = u_strdup(path);
    if (!c.path) return;
    c.size = size;
    c.mtime_sec = mtime_sec;
    c.mtime_nsec = mtime_nsec;
    c.provider = provider;
    v->items[v->len++] = c;
}

static bool u_ends_with_jsonl(const char *name) {
    size_t n = strlen(name);
    return n > 6 && memcmp(name + n - 6, ".jsonl", 6) == 0;
}

static void u_walk_dir(UsageManager *um, const char *dir_path, uint8_t provider,
                       int64_t since_sec, CandVec *out, int depth) {
    if (depth > 16 || u_is_stopping(um)) return;
    DIR *d = opendir(dir_path);
    if (!d) {
        if (errno != ENOENT && errno != ENOTDIR) {
            out->had_error[provider] = true;
        }
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (u_is_stopping(um)) break;
        const char *name = ent->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
            continue;
        }
        char full[PATH_MAX];
        int nw = snprintf(full, sizeof(full), "%s/%s", dir_path, name);
        if (nw <= 0 || (size_t)nw >= sizeof(full)) continue;

        struct stat st;
        if (lstat(full, &st) != 0) continue;
        if (S_ISLNK(st.st_mode)) continue;
        if (S_ISDIR(st.st_mode)) {
            u_walk_dir(um, full, provider, since_sec, out, depth + 1);
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;
        if (provider == 2) {
            if (strcmp(name, "transcript.jsonl") != 0) continue;
        } else if (provider == 3) {
            if (strcmp(name, "usage.json") == 0) {
                /* Primary structured Grok usage record */
            } else if (strcmp(name, "updates.jsonl") == 0) {
                /* Fallback only when sibling usage.json is absent (avoids double-counting) */
                char sibling_usage[PATH_MAX];
                int sn = snprintf(sibling_usage, sizeof(sibling_usage), "%s/usage.json", dir_path);
                struct stat ust;
                if (sn > 0 && (size_t)sn < sizeof(sibling_usage) && stat(sibling_usage, &ust) == 0) {
                    continue;
                }
            } else {
                continue;
            }
        } else {
            if (!u_ends_with_jsonl(name)) continue;
        }
        if (STAT_MTIME_SEC(st) < since_sec) continue;
        u_candvec_push(out, full, (int64_t)st.st_size,
                       STAT_MTIME_SEC(st),
                       STAT_MTIME_NSEC(st), provider);
    }
    closedir(d);
}

static int u_cand_cmp_size_desc(const void *a, const void *b) {
    const ScanCandidate *ca = (const ScanCandidate *)a;
    const ScanCandidate *cb = (const ScanCandidate *)b;
    if (ca->size != cb->size) return ca->size > cb->size ? -1 : 1;
    return strcmp(ca->path, cb->path);
}

typedef struct ParsePoolCtx {
    UsageManager *um;
    ScanCandidate *cands;
    size_t *parse_indices;
    size_t total_jobs;
    int64_t min_sec;
    int64_t max_dedup_sec;
    pthread_mutex_t mu;
    size_t next_job;
} ParsePoolCtx;

static void *u_parse_worker(void *arg) {
    ParsePoolCtx *ctx = (ParsePoolCtx *)arg;
    UWorkerScratch scratch;
    if (!u_worker_scratch_init(&scratch)) {
        return NULL;
    }

    for (;;) {
        if (u_is_stopping(ctx->um)) break;
        pthread_mutex_lock(&ctx->mu);
        size_t job = ctx->next_job;
        if (job < ctx->total_jobs) ctx->next_job++;
        pthread_mutex_unlock(&ctx->mu);
        if (job >= ctx->total_jobs) break;

        ScanCandidate *c = &ctx->cands[ctx->parse_indices[job]];
        c->parse_ok = u_parse_file(ctx->um, c->path, c->provider, ctx->min_sec, ctx->max_dedup_sec,
                                   &c->parsed_rows, &c->parsed_count,
                                   &c->parsed_overflows, &c->parsed_ov_count,
                                   &c->parsed_skipped, &scratch);
    }

    u_worker_scratch_free(&scratch);
    return NULL;
}

/* --- Compact 8-byte RowMap slots for cross-file dedup --- */

typedef struct RowMapSlot {
    uint32_t row_ref;  /* 1-based flat index across files, 0 = empty */
    uint32_t hash_tag; /* high 32 bits of key_hi for quick mismatch reject */
} RowMapSlot;

_Static_assert(sizeof(RowMapSlot) == 8, "RowMapSlot must be 8 bytes");

typedef struct RowMapC {
    RowMapSlot *slots;
    size_t cap;
    size_t len;
    const UsageFileCache *files;
    const uint32_t *file_base;
    size_t file_count;
} RowMapC;

static const UsageRowC *u_rowmap_resolve(const RowMapC *m, uint32_t ref, size_t *out_fi) {
    uint32_t flat = ref - 1u;
    size_t lo = 0, hi = m->file_count;
    while (lo + 1 < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (m->file_base[mid] <= flat) lo = mid;
        else hi = mid;
    }
    if (out_fi) *out_fi = lo;
    return &m->files[lo].rows[flat - m->file_base[lo]];
}

static bool u_rowmapc_init(RowMapC *m, size_t initial_cap, const UsageFileCache *files,
                           const uint32_t *file_base, size_t file_count) {
    size_t cap = 1024;
    while (cap < initial_cap * 2) cap *= 2;
    m->slots = (RowMapSlot *)u_mmap_alloc(cap * sizeof(RowMapSlot));
    if (!m->slots) return false;
    m->cap = cap;
    m->len = 0;
    m->files = files;
    m->file_base = file_base;
    m->file_count = file_count;
    return true;
}

static bool u_rowmapc_grow(RowMapC *m) {
    size_t ncap = m->cap * 2;
    RowMapSlot *ns = (RowMapSlot *)u_mmap_alloc(ncap * sizeof(RowMapSlot));
    if (!ns) return false;
    size_t mask = ncap - 1;
    for (size_t i = 0; i < m->cap; i++) {
        uint32_t ref = m->slots[i].row_ref;
        if (ref == 0) continue;
        const UsageRowC *r = u_rowmap_resolve(m, ref, NULL);
        size_t idx = (size_t)(r->key_lo & mask);
        while (ns[idx].row_ref != 0) idx = (idx + 1) & mask;
        ns[idx] = m->slots[i];
    }
    u_mmap_free(m->slots, m->cap * sizeof(RowMapSlot));
    m->slots = ns;
    m->cap = ncap;
    return true;
}

static void u_rowmapc_insert(RowMapC *m, uint32_t ref, size_t fi, const UsageRowC *row) {
    if ((m->len + 1) * 10 >= m->cap * 7) {
        if (!u_rowmapc_grow(m)) return;
    }
    uint32_t tag = (uint32_t)(row->key_hi >> 32);
    size_t mask = m->cap - 1;
    size_t idx = (size_t)(row->key_lo & mask);
    uint8_t prov = row->flags & USAGE_ROW_FLAG_PROV_MASK;

    while (m->slots[idx].row_ref != 0) {
        if (m->slots[idx].hash_tag == tag) {
            size_t pfi = 0;
            const UsageRowC *prior = u_rowmap_resolve(m, m->slots[idx].row_ref, &pfi);
            if (prior->key_lo == row->key_lo && prior->key_hi == row->key_hi &&
                (prior->flags & USAGE_ROW_FLAG_PROV_MASK) == prov) {
                UsageTokens ct = u_row_tokens(row, m->files[fi].overflows, m->files[fi].overflow_count);
                UsageTokens pt = u_row_tokens(prior, m->files[pfi].overflows, m->files[pfi].overflow_count);
                int64_t cur_tot = ct.input + ct.output;
                int64_t prev_tot = pt.input + pt.output;
                if (cur_tot > prev_tot || (u_tokens_eq(ct, pt) && row->at_ns > prior->at_ns)) {
                    m->slots[idx].row_ref = ref;
                }
                return;
            }
        }
        idx = (idx + 1) & mask;
    }
    m->slots[idx].row_ref = ref;
    m->slots[idx].hash_tag = tag;
    m->len++;
}

/* --- Open-addressing hash map for file cache lookup --- */

typedef struct FileCacheIndex {
    size_t *slots;
    size_t cap;
} FileCacheIndex;

static bool u_fcidx_build(FileCacheIndex *idx, const UsageFileCache *files, size_t count) {
    size_t cap = 1024;
    while (cap < (count + 1) * 2) cap *= 2;
    idx->slots = (size_t *)calloc(cap, sizeof(size_t));
    if (!idx->slots) return false;
    idx->cap = cap;
    size_t mask = cap - 1;
    for (size_t i = 0; i < count; i++) {
        uint64_t h = u_fnv1a(files[i].path, strlen(files[i].path));
        size_t pos = (size_t)(h & mask);
        while (idx->slots[pos] != 0) pos = (pos + 1) & mask;
        idx->slots[pos] = i + 1;
    }
    return true;
}

static bool u_fcidx_find(const FileCacheIndex *idx, const UsageFileCache *files,
                         const char *path, size_t *out_i) {
    if (!idx->slots || idx->cap == 0) return false;
    uint64_t h = u_fnv1a(path, strlen(path));
    size_t mask = idx->cap - 1;
    size_t pos = (size_t)(h & mask);
    while (idx->slots[pos] != 0) {
        size_t fi = idx->slots[pos] - 1;
        if (strcmp(files[fi].path, path) == 0) {
            *out_i = fi;
            return true;
        }
        pos = (pos + 1) & mask;
    }
    return false;
}

/* --- Model map & sorting --- */

typedef struct ModelVec {
    UsageModel *items;
    size_t len;
    size_t cap;
} ModelVec;

static bool u_modelvec_add(ModelVec *mv, const char *name, uint8_t prov,
                           const char *tier_s, UsageTokens tok) {
    for (size_t i = 0; i < mv->len; i++) {
        if (strcmp(mv->items[i].model, name) == 0) {
            u_totals_add(&mv->items[i].totals, prov, name, tier_s, tok);
            return true;
        }
    }
    if (mv->len >= mv->cap) {
        size_t ncap = mv->cap ? mv->cap * 2 : 16;
        UsageModel *ni = (UsageModel *)realloc(mv->items, ncap * sizeof(UsageModel));
        if (!ni) return false;
        mv->items = ni;
        mv->cap = ncap;
    }
    size_t idx = mv->len++;
    memset(&mv->items[idx], 0, sizeof(UsageModel));
    mv->items[idx].model = u_strdup(name);
    if (!mv->items[idx].model) {
        mv->len--;
        return false;
    }
    u_totals_add(&mv->items[idx].totals, prov, name, tier_s, tok);
    return true;
}

static int u_model_cmp(const void *a, const void *b) {
    const UsageModel *ma = (const UsageModel *)a;
    const UsageModel *mb = (const UsageModel *)b;
    if (ma->totals.tokens != mb->totals.tokens) {
        return ma->totals.tokens > mb->totals.tokens ? -1 : 1;
    }
    return strcmp(ma->model, mb->model);
}

/* --- Root directory resolution --- */

static void u_usage_root(const char *home_dir, uint8_t provider, char *out, size_t cap) {
    const char *env_name = (provider == 3) ? "GROK_HOME"
                         : ((provider == 1) ? "CLAUDE_CONFIG_DIR" : "CODEX_HOME");
    const char *fallback = (provider == 3) ? ".grok"
                         : ((provider == 1) ? ".claude" : ".codex");
    const char *val = getenv(env_name);
    if (val) {
        while (*val && isspace((unsigned char)*val)) val++;
        size_t len = strlen(val);
        while (len > 0 && isspace((unsigned char)val[len - 1])) len--;
        if (len > 0 && len < cap) {
            memcpy(out, val, len);
            out[len] = '\0';
            return;
        }
    }
    snprintf(out, cap, "%s/%s", home_dir, fallback);
}

/* --- Local collection --- */

static void u_init_empty_report(UsageReport *r, const char *host_name, time_t now) {
    memset(r, 0, sizeof(*r));
    struct tm lt;
    localtime_r(&now, &lt);
    snprintf(r->host, sizeof(r->host), "%s", host_name ? host_name : "");
    snprintf(r->day, sizeof(r->day), "%04d-%02d-%02d",
             lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
#ifdef _WIN32
    if (strftime(r->zone, sizeof(r->zone), "%Z", &lt) == 0) {
        snprintf(r->zone, sizeof(r->zone), "UTC");
    }
#else
    snprintf(r->zone, sizeof(r->zone), "%s", lt.tm_zone ? lt.tm_zone : "UTC");
#endif
    r->updated_at = (int64_t)now;
    r->provider_count = USAGE_PROVIDER_COUNT;
    r->providers[0].provider = "codex";
    r->providers[1].provider = "claude";
    r->providers[2].provider = "antigravity";
    r->providers[3].provider = "grok";
}

static void u_collect_local(UsageManager *um, time_t now, UsageReport *out_report) {
    pthread_mutex_lock(&um->scan_mu);
    while (um->scan_busy) {
        pthread_cond_wait(&um->scan_cv, &um->scan_mu);
    }
    um->scan_busy = true;
    pthread_mutex_unlock(&um->scan_mu);

    u_init_empty_report(out_report, um->host_name, now);

    struct tm lt;
    localtime_r(&now, &lt);
    struct tm mid_tm = lt;
    mid_tm.tm_hour = 0;
    mid_tm.tm_min = 0;
    mid_tm.tm_sec = 0;
    mid_tm.tm_isdst = -1;
    time_t midnight = mktime(&mid_tm);

    struct tm since_tm = mid_tm;
    since_tm.tm_mday -= 29;
    since_tm.tm_isdst = -1;
    time_t since = mktime(&since_tm);
    int64_t min_sec = (int64_t)since - 86400;
    int64_t max_sec = (int64_t)now + 60;

    CandVec cands;
    memset(&cands, 0, sizeof(cands));

    for (uint8_t prov = 0; prov < USAGE_PROVIDER_COUNT && !u_is_stopping(um); prov++) {
        char root[PATH_MAX];
        if (prov == 0) {
            u_usage_root(um->home_dir, 0, root, sizeof(root));
            char sub[PATH_MAX];
            snprintf(sub, sizeof(sub), "%s/sessions", root);
            u_walk_dir(um, sub, 0, (int64_t)since, &cands, 0);
            snprintf(sub, sizeof(sub), "%s/archived_sessions", root);
            u_walk_dir(um, sub, 0, (int64_t)since, &cands, 0);
        } else if (prov == 1) {
            u_usage_root(um->home_dir, 1, root, sizeof(root));
            char sub[PATH_MAX];
            snprintf(sub, sizeof(sub), "%s/projects", root);
            u_walk_dir(um, sub, 1, (int64_t)since, &cands, 0);
        } else if (prov == 2) {
            snprintf(root, sizeof(root), "%s/.gemini/antigravity/brain", um->home_dir);
            u_walk_dir(um, root, 2, (int64_t)since, &cands, 0);
        } else if (prov == 3) {
            u_usage_root(um->home_dir, 3, root, sizeof(root));
            char sub[PATH_MAX];
            snprintf(sub, sizeof(sub), "%s/sessions", root);
            u_walk_dir(um, sub, 3, (int64_t)since, &cands, 0);
        }
    }

    if (cands.len > 1) {
        qsort(cands.items, cands.len, sizeof(ScanCandidate), u_cand_cmp_size_desc);
    }

    for (size_t i = 0; i < um->file_count; i++) {
        um->files[i].seen = false;
    }

    FileCacheIndex fcidx = {0};
    u_fcidx_build(&fcidx, um->files, um->file_count);

    size_t *parse_indices = NULL;
    size_t parse_count = 0;
    if (cands.len > 0) {
        parse_indices = (size_t *)malloc(cands.len * sizeof(size_t));
    }

    for (size_t i = 0; i < cands.len; i++) {
        ScanCandidate *c = &cands.items[i];
        size_t fi = 0;
        if (u_fcidx_find(&fcidx, um->files, c->path, &fi)) {
            UsageFileCache *fc = &um->files[fi];
            fc->seen = true;
            if (fc->size == c->size && fc->mtime_sec == c->mtime_sec &&
                fc->mtime_nsec == c->mtime_nsec && fc->min_sec <= min_sec) {
                c->needs_parse = false;
                continue;
            }
        }
        c->needs_parse = true;
        if (parse_indices) {
            parse_indices[parse_count++] = i;
        }
    }
    free(fcidx.slots);

    /* Run parallel worker pool over uncached/modified files */
    if (parse_count > 0 && parse_indices && !u_is_stopping(um)) {
        size_t nthreads = USAGE_SCAN_THREADS;
        if (parse_count < nthreads) nthreads = parse_count;
        if (nthreads == 1) {
            UWorkerScratch scratch;
            if (u_worker_scratch_init(&scratch)) {
                ScanCandidate *c = &cands.items[parse_indices[0]];
                c->parse_ok = u_parse_file(um, c->path, c->provider, min_sec, max_sec,
                                           &c->parsed_rows, &c->parsed_count,
                                           &c->parsed_overflows, &c->parsed_ov_count,
                                           &c->parsed_skipped, &scratch);
                u_worker_scratch_free(&scratch);
            }
        } else {
            ParsePoolCtx pctx;
            pctx.um = um;
            pctx.cands = cands.items;
            pctx.parse_indices = parse_indices;
            pctx.total_jobs = parse_count;
            pctx.min_sec = min_sec;
            pctx.max_dedup_sec = max_sec;
            pctx.next_job = 0;
            pthread_mutex_init(&pctx.mu, NULL);
            pthread_t tids[USAGE_SCAN_THREADS];
            size_t started = 0;
            for (size_t t = 0; t < nthreads; t++) {
                if (pthread_create(&tids[started], NULL, u_parse_worker, &pctx) == 0) {
                    started++;
                }
            }
            if (started == 0) {
                u_parse_worker(&pctx);
            }
            for (size_t t = 0; t < started; t++) {
                pthread_join(tids[t], NULL);
            }
            pthread_mutex_destroy(&pctx.mu);
        }
    }
    free(parse_indices);

    /* Merge newly parsed files into um->files cache */
    if (!u_is_stopping(um)) {
        FileCacheIndex fcidx2 = {0};
        u_fcidx_build(&fcidx2, um->files, um->file_count);
        for (size_t i = 0; i < cands.len; i++) {
            ScanCandidate *c = &cands.items[i];
            if (!c->needs_parse) continue;
            if (!c->parse_ok) {
                cands.had_error[c->provider] = true;
                continue;
            }
            size_t fi = 0;
            if (u_fcidx_find(&fcidx2, um->files, c->path, &fi)) {
                u_file_cache_free(&um->files[fi]);
                UsageFileCache *fc = &um->files[fi];
                fc->path = u_strdup(c->path);
                fc->size = c->size;
                fc->mtime_sec = c->mtime_sec;
                fc->mtime_nsec = c->mtime_nsec;
                fc->min_sec = min_sec;
                fc->rows = c->parsed_rows;
                fc->row_count = c->parsed_count;
                fc->overflows = c->parsed_overflows;
                fc->overflow_count = c->parsed_ov_count;
                fc->skipped = c->parsed_skipped;
                fc->provider = c->provider;
                fc->seen = true;
                c->parsed_rows = NULL;
                c->parsed_count = 0;
                c->parsed_overflows = NULL;
                c->parsed_ov_count = 0;
            } else {
                if (um->file_count >= um->file_cap) {
                    size_t ncap = um->file_cap ? um->file_cap * 2 : 512;
                    UsageFileCache *nf = (UsageFileCache *)realloc(um->files, ncap * sizeof(UsageFileCache));
                    if (!nf) continue;
                    um->files = nf;
                    um->file_cap = ncap;
                }
                UsageFileCache *fc = &um->files[um->file_count++];
                memset(fc, 0, sizeof(*fc));
                fc->path = u_strdup(c->path);
                fc->size = c->size;
                fc->mtime_sec = c->mtime_sec;
                fc->mtime_nsec = c->mtime_nsec;
                fc->min_sec = min_sec;
                fc->rows = c->parsed_rows;
                fc->row_count = c->parsed_count;
                fc->overflows = c->parsed_overflows;
                fc->overflow_count = c->parsed_ov_count;
                fc->skipped = c->parsed_skipped;
                fc->provider = c->provider;
                fc->seen = true;
                c->parsed_rows = NULL;
                c->parsed_count = 0;
                c->parsed_overflows = NULL;
                c->parsed_ov_count = 0;
            }
        }
        free(fcidx2.slots);
    }

    for (size_t i = 0; i < cands.len; i++) {
        free(cands.items[i].path);
        free(cands.items[i].parsed_rows);
        free(cands.items[i].parsed_overflows);
    }
    free(cands.items);

    /* Prune unseen files and build flat prefix-sum table */
    size_t write_idx = 0;
    size_t total_rows = 0;
    for (size_t i = 0; i < um->file_count; i++) {
        if (!um->files[i].seen) {
            u_file_cache_free(&um->files[i]);
        } else {
            total_rows += um->files[i].row_count;
            if (write_idx != i) um->files[write_idx] = um->files[i];
            write_idx++;
        }
    }
    um->file_count = write_idx;

    uint32_t *file_base = (uint32_t *)malloc((um->file_count + 1) * sizeof(uint32_t));
    if (file_base) {
        uint32_t acc = 0;
        for (size_t i = 0; i < um->file_count; i++) {
            file_base[i] = acc;
            acc += (uint32_t)um->files[i].row_count;
        }
        file_base[um->file_count] = acc;

        RowMapC rmap = {0};
        if (u_rowmapc_init(&rmap, total_rows < 1024 ? 1024 : total_rows,
                           um->files, file_base, um->file_count)) {
            int64_t since_ns = (int64_t)since * 1000000000LL;
            int64_t max_ns = max_sec * 1000000000LL;
            int64_t mid_ns = (int64_t)midnight * 1000000000LL;

            for (size_t i = 0; i < um->file_count; i++) {
                UsageFileCache *fc = &um->files[i];
                out_report->providers[fc->provider].skipped += fc->skipped;
                uint32_t base_ref = file_base[i] + 1u;
                for (size_t j = 0; j < fc->row_count; j++) {
                    const UsageRowC *row = &fc->rows[j];
                    if (row->at_ns < since_ns || row->at_ns > max_ns) continue;
                    u_rowmapc_insert(&rmap, base_ref + (uint32_t)j, i, row);
                }
            }

            ModelVec mvec_codex = {0};
            ModelVec mvec_claude = {0};
            ModelVec mvec_agy = {0};
            ModelVec mvec_grok = {0};
            ModelVec *mvec_ptrs[USAGE_PROVIDER_COUNT] = {
                &mvec_codex, &mvec_claude, &mvec_agy, &mvec_grok
            };

            pthread_mutex_lock(&um->intern_mu);
            for (size_t i = 0; i < rmap.cap; i++) {
                uint32_t ref = rmap.slots[i].row_ref;
                if (ref == 0) continue;
                size_t fi = 0;
                const UsageRowC *row = u_rowmap_resolve(&rmap, ref, &fi);
                uint8_t prov = row->flags & USAGE_ROW_FLAG_PROV_MASK;
                if (prov >= USAGE_PROVIDER_COUNT) continue;
                const char *model_s = u_model_str(um, row->model_idx);
                const char *tier_s = u_tier_str(um, row->tier_idx);
                UsageTokens tok = u_row_tokens(row, um->files[fi].overflows, um->files[fi].overflow_count);

                ProviderUsage *pu = &out_report->providers[prov];
                u_totals_add(&pu->days30, prov, model_s, tier_s, tok);
                if (row->at_ns >= mid_ns) {
                    u_totals_add(&pu->today, prov, model_s, tier_s, tok);
                }
                (void)u_modelvec_add(mvec_ptrs[prov], model_s, prov, tier_s, tok);
            }
            pthread_mutex_unlock(&um->intern_mu);

            for (uint8_t prov = 0; prov < USAGE_PROVIDER_COUNT; prov++) {
                ProviderUsage *pu = &out_report->providers[prov];
                ModelVec *mv = mvec_ptrs[prov];
                pu->local_at = (int64_t)now;
                if (cands.had_error[prov]) {
                    snprintf(pu->local_error, sizeof(pu->local_error),
                             "Some Local Logs Could Not Be Read");
                }
                u_totals_finish(&pu->today);
                u_totals_finish(&pu->days30);
                for (size_t k = 0; k < mv->len; k++) {
                    u_totals_finish(&mv->items[k].totals);
                }
                if (mv->len > 1) {
                    qsort(mv->items, mv->len, sizeof(UsageModel), u_model_cmp);
                }
                pu->models = mv->items;
                pu->model_count = mv->len;
            }
            u_mmap_free(rmap.slots, rmap.cap * sizeof(RowMapSlot));
        }
        free(file_base);
    }

#ifdef __APPLE__
    /* Release temporary scan scratch pages back to macOS immediately */
    (void)malloc_zone_pressure_relief(NULL, 0);
#endif

    pthread_mutex_lock(&um->scan_mu);
    um->scan_busy = false;
    pthread_cond_signal(&um->scan_cv);
    pthread_mutex_unlock(&um->scan_mu);
}

/* --- Subprocess helper via posix_spawn --- */

static bool u_spawn_capture(UsageManager *um, const char *exe, char *const argv[],
                            const char *stdin_data, size_t stdin_len,
                            int timeout_ms, StrBuf *out_buf) {
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (pipe(out_pipe) != 0) return false;
    (void)fcntl(out_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_pipe[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);

    if (stdin_data && stdin_len > 0) {
        if (pipe(in_pipe) != 0) {
            close(out_pipe[0]);
            close(out_pipe[1]);
            return false;
        }
        (void)fcntl(in_pipe[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(in_pipe[1], F_SETFD, FD_CLOEXEC);
    }

    int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (in_pipe[0] >= 0) {
        posix_spawn_file_actions_adddup2(&fa, in_pipe[0], STDIN_FILENO);
    } else if (devnull >= 0) {
        posix_spawn_file_actions_adddup2(&fa, devnull, STDIN_FILENO);
    }
    posix_spawn_file_actions_adddup2(&fa, out_pipe[1], STDOUT_FILENO);
    if (devnull >= 0) {
        posix_spawn_file_actions_adddup2(&fa, devnull, STDERR_FILENO);
    }

    pid_t pid = -1;
    int rc = posix_spawn(&pid, exe, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (devnull >= 0) close(devnull);
    close(out_pipe[1]);
    if (in_pipe[0] >= 0) close(in_pipe[0]);

    if (rc != 0) {
        close(out_pipe[0]);
        if (in_pipe[1] >= 0) close(in_pipe[1]);
        return false;
    }

    if (in_pipe[1] >= 0) {
        size_t written = 0;
        while (written < stdin_len) {
            ssize_t w = write(in_pipe[1], stdin_data + written, stdin_len - written);
            if (w < 0) {
                if (errno == EINTR) continue;
                break;
            }
            written += (size_t)w;
        }
        close(in_pipe[1]);
    }

    uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
    bool timed_out = false;
    char tmp[8192];
    for (;;) {
        if (u_is_stopping(um)) {
            timed_out = true;
            break;
        }
        uint64_t now_ms = monotonic_ms();
        if (now_ms >= deadline) {
            timed_out = true;
            break;
        }
        int wait_ms = (int)(deadline - now_ms);
        if (wait_ms > 200) wait_ms = 200;

        struct pollfd pfd;
        pfd.fd = out_pipe[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        ssize_t n = read(out_pipe[0], tmp, sizeof(tmp));
        if (n > 0) {
            if (out_buf->len + (size_t)n > 2u * 1024u * 1024u) {
                timed_out = true;
                break;
            }
            if (!strbuf_append(out_buf, tmp, (size_t)n)) {
                timed_out = true;
                break;
            }
        } else if (n == 0) {
            break;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            break;
        }
    }

    close(out_pipe[0]);
    if (timed_out) {
        kill(pid, SIGKILL);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return !timed_out && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* --- Quota fetching (matches usage_quota.go + usage_credentials_darwin.go) --- */

static yyjson_doc *u_read_json_file(const char *path) {
    uint8_t *data = NULL;
    size_t len = 0;
    if (!read_file_bounded(path, 2u * 1024u * 1024u, &data, &len)) {
        return NULL;
    }
    yyjson_doc *doc = yyjson_read((const char *)data, len, 0);
    free(data);
    return doc;
}

static yyjson_doc *u_fetch_quota_json(UsageManager *um, const char *url,
                                      const char *headers, char *err_buf, size_t err_cap) {
    char *argv[] = {
        (char *)"curl",
        (char *)"--silent",
        (char *)"--show-error",
        (char *)"--fail",
        (char *)"--max-time",
        (char *)"20",
        (char *)"--max-filesize",
        (char *)"1048576",
        (char *)"--header",
        (char *)"@-",
        (char *)url,
        NULL
    };
    StrBuf resp;
    strbuf_init(&resp);
#ifdef _WIN32
    const char *curl_bin = "C:\\Windows\\System32\\curl.exe";
    if (access(curl_bin, F_OK) != 0) curl_bin = "curl.exe";
    bool ok = u_spawn_capture(um, curl_bin, argv, headers, strlen(headers), 22000, &resp);
#else
    bool ok = u_spawn_capture(um, "/usr/bin/curl", argv, headers, strlen(headers), 22000, &resp);
#endif
    if (!ok) {
        strbuf_free(&resp);
        snprintf(err_buf, err_cap,
                 "Could Not Read Subscription Limits. Check the Provider Sign-In and Internet Connection");
        return NULL;
    }
    yyjson_doc *doc = yyjson_read(resp.data, resp.len, 0);
    strbuf_free(&resp);
    if (!doc || !yyjson_is_obj(yyjson_doc_get_root(doc))) {
        if (doc) yyjson_doc_free(doc);
        snprintf(err_buf, err_cap, "Provider Returned an Invalid Usage Response");
        return NULL;
    }
    return doc;
}

static yyjson_doc *u_read_claude_keychain(UsageManager *um) {
#ifndef __APPLE__
    (void)um;
    return NULL;
#else
    char *argv[] = {
        (char *)"security",
        (char *)"find-generic-password",
        (char *)"-s",
        (char *)"Claude Code-credentials",
        (char *)"-w",
        NULL
    };
    StrBuf out;
    strbuf_init(&out);
    bool ok = u_spawn_capture(um, "/usr/bin/security", argv, NULL, 0, 8000, &out);
    if (!ok || out.len == 0) {
        strbuf_free(&out);
        return NULL;
    }
    yyjson_doc *doc = yyjson_read(out.data, out.len, 0);
    strbuf_free(&out);
    if (doc && !yyjson_is_obj(yyjson_doc_get_root(doc))) {
        yyjson_doc_free(doc);
        return NULL;
    }
    return doc;
#endif
}

static bool u_parse_quota_window(const char *label, yyjson_val *val, int64_t minutes,
                                 UsageWindow *out_w) {
    if (!val || !yyjson_is_obj(val)) return false;
    double used = 0.0;
    if (!u_quota_number(yyjson_obj_get(val, "used_percent"), &used) &&
        !u_quota_number(yyjson_obj_get(val, "utilization"), &used)) {
        return false;
    }
    int64_t reset_at = u_token_int(val, "reset_at");
    if (reset_at == 0) {
        size_t rlen = 0;
        const char *rs = u_get_str(val, "resets_at", &rlen);
        UsageTs rts = u_parse_rfc3339(rs, rlen);
        if (rts.valid) reset_at = rts.sec;
    }
    int64_t lws = u_token_int(val, "limit_window_seconds");
    if (lws > 0) minutes = lws / 60;
    if (used < 0.0) used = 0.0;
    if (used > 100.0) used = 100.0;

    memset(out_w, 0, sizeof(*out_w));
    snprintf(out_w->label, sizeof(out_w->label), "%s", label);
    out_w->used = used;
    out_w->remaining = 100.0 - used;
    out_w->reset_at = reset_at;
    out_w->minutes = minutes;
    return true;
}

static void u_add_codex_limit_group(ProviderUsage *p, const char *label, yyjson_val *details) {
    if (!details || !yyjson_is_obj(details)) return;
    static const char *const kKeys[2] = {"primary_window", "secondary_window"};
    for (int i = 0; i < 2; i++) {
        yyjson_val *v = yyjson_obj_get(details, kKeys[i]);
        if (!v || !yyjson_is_obj(v)) continue;
        int64_t minutes = u_token_int(v, "limit_window_seconds") / 60;
        char name[96];
        if (minutes >= 10080) {
            snprintf(name, sizeof(name), "%s%sWeekly", label, label[0] ? " " : "");
        } else if (minutes == 300) {
            snprintf(name, sizeof(name), "%s%s5-Hour", label, label[0] ? " " : "");
        } else if (minutes > 0) {
            if (minutes % 60 == 0) {
                snprintf(name, sizeof(name), "%s%s%" PRId64 "-Hour",
                         label, label[0] ? " " : "", minutes / 60);
            } else {
                snprintf(name, sizeof(name), "%s%s%" PRId64 "-Minute",
                         label, label[0] ? " " : "", minutes);
            }
        } else {
            snprintf(name, sizeof(name), "%s", label);
        }
        UsageWindow w;
        if (u_parse_quota_window(name, v, minutes, &w)) {
            u_provider_add_window(p, &w);
        }
    }
}

static void u_apply_plan_label(const char *home_dir, ProviderUsage *p, const char *account) {
    if (!account || !account[0]) return;
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/.fastcontrol/usage-plans.json", home_dir);
    yyjson_doc *doc = u_read_json_file(path);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *label = yyjson_obj_get(root, p->provider);
    if (label && yyjson_is_obj(label)) {
        unsigned char digest[32];
        unsigned int dlen = 0;
        if (EVP_Digest(account, strlen(account), digest, &dlen, EVP_sha256(), NULL) == 1 && dlen == 32) {
            char fp[65];
            static const char hex[] = "0123456789abcdef";
            for (int i = 0; i < 32; i++) {
                fp[i * 2] = hex[(digest[i] >> 4) & 0x0f];
                fp[i * 2 + 1] = hex[digest[i] & 0x0f];
            }
            fp[64] = '\0';
            const char *want_acc = u_get_str(label, "account", NULL);
            const char *base_plan = u_get_str(label, "basePlan", NULL);
            const char *val = u_get_str(label, "label", NULL);
            if (strcmp(want_acc, fp) == 0 && strcmp(base_plan, p->plan) == 0 &&
                (strcmp(val, "Pro 20X") == 0 || strcmp(val, "Pro 5X") == 0)) {
                snprintf(p->plan, sizeof(p->plan), "%s", val);
            }
        }
    }
    yyjson_doc_free(doc);
}

static void u_apply_codex_quota(ProviderUsage *p, yyjson_val *data) {
    snprintf(p->plan, sizeof(p->plan), "%s", u_get_str(data, "plan_type", NULL));
    u_add_codex_limit_group(p, "", yyjson_obj_get(data, "rate_limit"));
    u_add_codex_limit_group(p, "Code Review", yyjson_obj_get(data, "code_review_rate_limit"));
    yyjson_val *addl = yyjson_obj_get(data, "additional_rate_limits");
    if (addl && yyjson_is_arr(addl)) {
        size_t idx, max_i;
        yyjson_val *entry;
        yyjson_arr_foreach(addl, idx, max_i, entry) {
            if (!yyjson_is_obj(entry)) continue;
            const char *name = u_get_str(entry, "limit_name", NULL);
            if (!name[0]) name = u_get_str(entry, "limit_id", NULL);
            u_add_codex_limit_group(p, name, yyjson_obj_get(entry, "rate_limit"));
        }
    }
    yyjson_val *credits = yyjson_obj_get(data, "credits");
    if (credits && yyjson_is_obj(credits)) {
        double bal = 0.0;
        if (u_quota_number(yyjson_obj_get(credits, "balance"), &bal) && bal >= 0.0) {
            p->has_credits = true;
            p->credits = bal;
        }
    }
    yyjson_val *rc = yyjson_obj_get(data, "rate_limit_reset_credits");
    if (rc && yyjson_is_obj(rc)) {
        double cnt = 0.0;
        if (u_quota_number(yyjson_obj_get(rc, "available_count"), &cnt) && cnt >= 0.0) {
            p->has_reset_credits = true;
            p->reset_credits = (int64_t)cnt;
        }
    }
    if (p->window_count == 0) {
        snprintf(p->quota_error, sizeof(p->quota_error),
                 "This Account Did Not Report Subscription Limit Windows");
    }
}

static void u_apply_claude_quota(ProviderUsage *p, yyjson_val *data) {
    static const struct {
        const char *key;
        const char *label;
        int64_t minutes;
    } kWindows[] = {
        {"five_hour", "5-Hour", 300},
        {"seven_day", "Weekly", 10080},
        {"seven_day_opus", "Opus Weekly", 10080},
        {"seven_day_sonnet", "Sonnet Weekly", 10080},
        {"seven_day_oauth_apps", "OAuth Apps Weekly", 10080},
    };
    for (size_t i = 0; i < sizeof(kWindows) / sizeof(kWindows[0]); i++) {
        yyjson_val *v = yyjson_obj_get(data, kWindows[i].key);
        UsageWindow w;
        if (u_parse_quota_window(kWindows[i].label, v, kWindows[i].minutes, &w)) {
            u_provider_add_window(p, &w);
        }
    }
    if (p->window_count == 0) {
        snprintf(p->quota_error, sizeof(p->quota_error),
                 "This Account Did Not Report Subscription Limit Windows");
    }
}

static bool u_find_agy_binary(const char *home_dir, char *out_path, size_t out_cap) {
    if (!out_path || out_cap == 0u) return false;
    out_path[0] = '\0';
    const char *env_bin = getenv("AGY_BIN");
    if (env_bin && env_bin[0] != '\0' && access(env_bin, X_OK) == 0) {
        snprintf(out_path, out_cap, "%s", env_bin);
        return true;
    }
    if (home_dir && home_dir[0] != '\0') {
        snprintf(out_path, out_cap, "%s/.local/bin/agy", home_dir);
        if (access(out_path, X_OK) == 0) return true;
        snprintf(out_path, out_cap, "%s/.antigravity/bin/agy", home_dir);
        if (access(out_path, X_OK) == 0) return true;
    }
    static const char *const kPaths[] = {
        "/opt/homebrew/bin/agy",
        "/usr/local/bin/agy",
        "/usr/bin/agy",
    };
    for (size_t i = 0; i < sizeof(kPaths) / sizeof(kPaths[0]); i++) {
        if (access(kPaths[i], X_OK) == 0) {
            snprintf(out_path, out_cap, "%s", kPaths[i]);
            return true;
        }
    }
    out_path[0] = '\0';
    return false;
}

static bool u_apply_agy_cli_usage(ProviderUsage *p, yyjson_val *root) {
    yyjson_val *cmd = yyjson_obj_get(root, "command");
    yyjson_val *data = yyjson_obj_get(cmd, "data");
    yyjson_val *groups = yyjson_obj_get(data, "groups");
    if (!groups || !yyjson_is_arr(groups)) return false;

    size_t added = 0;
    size_t gi = 0u, gmax = 0u;
    yyjson_val *grp = NULL;
    yyjson_arr_foreach(groups, gi, gmax, grp) {
        const char *gname = u_get_str(grp, "name", NULL);
        const char *prefix = "Antigravity";
        if (strcasestr(gname, "gemini") != NULL) {
            prefix = "Gemini";
        } else if (strcasestr(gname, "claude") != NULL || strcasestr(gname, "gpt") != NULL) {
            prefix = "Claude And GPT";
        }
        yyjson_val *buckets = yyjson_obj_get(grp, "buckets");
        if (!buckets || !yyjson_is_arr(buckets)) continue;
        size_t bi = 0u, bmax = 0u;
        yyjson_val *bk = NULL;
        yyjson_arr_foreach(buckets, bi, bmax, bk) {
            double frac = 0.0;
            if (!u_quota_number(yyjson_obj_get(bk, "remaining_fraction"), &frac)) continue;
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;

            const char *win_kind = u_get_str(bk, "window", NULL);
            const char *win_name = u_get_str(bk, "name", NULL);
            bool is_weekly = (strcasecmp(win_kind, "weekly") == 0 || strcasestr(win_name, "weekly") != NULL);
            bool is_5h = (strcasecmp(win_kind, "5h") == 0 || strcasestr(win_name, "five hour") != NULL ||
                          strcasestr(win_name, "5-hour") != NULL);

            UsageWindow w;
            memset(&w, 0, sizeof(w));
            if (is_weekly) {
                snprintf(w.label, sizeof(w.label), "%s Weekly", prefix);
                w.minutes = 10080;
            } else if (is_5h) {
                snprintf(w.label, sizeof(w.label), "%s 5-Hour", prefix);
                w.minutes = 300;
            } else {
                snprintf(w.label, sizeof(w.label), "%s %s", prefix, win_name[0] ? win_name : "Limit");
                w.minutes = 0;
            }
            w.remaining = round(frac * 100.0);
            w.used = 100.0 - w.remaining;

            size_t rt_len = 0u;
            const char *rt_str = u_get_str(bk, "reset_time", &rt_len);
            if (rt_len > 0u) {
                UsageTs rts = u_parse_rfc3339(rt_str, rt_len);
                if (rts.valid) w.reset_at = rts.sec;
            }
            u_provider_add_window(p, &w);
            added++;
        }
    }
    return added > 0;
}

static void u_fetch_antigravity_quota(UsageManager *um, ProviderUsage *p) {
    p->provider = "antigravity";

    /* 1. Prefer `agy usage --json` which returns BOTH Weekly and 5-Hour buckets for Gemini + Claude/GPT. */
    bool cli_ok = false;
    char agy_bin[PATH_MAX];
    if (u_find_agy_binary(um->home_dir, agy_bin, sizeof(agy_bin))) {
        char *argv[] = {
            agy_bin,
            (char *)"usage",
            (char *)"--json",
            NULL
        };
        StrBuf out;
        strbuf_init(&out);
        if (u_spawn_capture(um, agy_bin, argv, NULL, 0u, 12000, &out) && out.len > 0u) {
            yyjson_doc *cdoc = yyjson_read(out.data, out.len, 0);
            if (cdoc) {
                cli_ok = u_apply_agy_cli_usage(p, yyjson_doc_get_root(cdoc));
                yyjson_doc_free(cdoc);
            }
        }
        strbuf_free(&out);
    }

    /* 2. Query loopback Hub LS GetUserStatus for plan tier (and fallback 5-hour windows if agy CLI missed). */
    char daemon_dir[PATH_MAX];
    snprintf(daemon_dir, sizeof(daemon_dir), "%s/.gemini/antigravity/daemon", um->home_dir);

    AgyDaemonInfo daemon;
    memset(&daemon, 0, sizeof(daemon));
    if (agy_discover_daemon_dir(daemon_dir, 400, &daemon)) {
        AgyRpcResponse resp;
        memset(&resp, 0, sizeof(resp));
        RelayStatus st = agy_rpc_unary(
            &daemon, AGY_SVC_LS, "GetUserStatus", AGY_HDR_LS_CSRF,
            "{}", 2u, 4000, -1, NULL, &resp
        );
        agy_daemon_info_clear(&daemon);

        if (st == STATUS_OK && resp.body && resp.body_len > 0u) {
            yyjson_doc *doc = yyjson_read(resp.body, resp.body_len, 0);
            if (doc) {
                yyjson_val *root = yyjson_doc_get_root(doc);
                yyjson_val *us = yyjson_obj_get(root, "userStatus");
                yyjson_val *tier = yyjson_obj_get(us, "userTier");
                const char *tier_name = u_get_str(tier, "name", NULL);
                if (tier_name[0] != '\0') {
                    snprintf(p->plan, sizeof(p->plan), "%s", tier_name);
                }

                if (!cli_ok) {
                    bool has_gem = false;
                    double gem_min = 1.0;
                    int64_t gem_reset = 0;
                    bool has_cg = false;
                    double cg_min = 1.0;
                    int64_t cg_reset = 0;

                    yyjson_val *cc = yyjson_obj_get(us, "cascadeModelConfigData");
                    yyjson_val *configs = yyjson_obj_get(cc, "clientModelConfigs");
                    if (configs && yyjson_is_arr(configs)) {
                        size_t idx = 0u, mx = 0u;
                        yyjson_val *mc = NULL;
                        yyjson_arr_foreach(configs, idx, mx, mc) {
                            const char *label = u_get_str(mc, "label", NULL);
                            yyjson_val *qi = yyjson_obj_get(mc, "quotaInfo");
                            if (!qi || !yyjson_is_obj(qi)) continue;
                            double frac = 0.0;
                            if (!u_quota_number(yyjson_obj_get(qi, "remainingFraction"), &frac)) continue;
                            if (frac < 0.0) frac = 0.0;
                            if (frac > 1.0) frac = 1.0;
                            size_t rt_len = 0u;
                            const char *rt_str = u_get_str(qi, "resetTime", &rt_len);
                            UsageTs rts = u_parse_rfc3339(rt_str, rt_len);
                            int64_t reset_sec = rts.valid ? rts.sec : 0;

                            bool is_gem = (strcasestr(label, "gemini") != NULL || strcasestr(label, "orchestrator") != NULL);
                            bool is_cg = (strcasestr(label, "claude") != NULL || strcasestr(label, "gpt") != NULL ||
                                          strcasestr(label, "openai") != NULL);
                            if (is_gem) {
                                if (!has_gem || frac < gem_min) {
                                    has_gem = true;
                                    gem_min = frac;
                                    gem_reset = reset_sec;
                                }
                            } else if (is_cg) {
                                if (!has_cg || frac < cg_min) {
                                    has_cg = true;
                                    cg_min = frac;
                                    cg_reset = reset_sec;
                                }
                            }
                        }
                    }

                    if (has_gem) {
                        UsageWindow w;
                        memset(&w, 0, sizeof(w));
                        snprintf(w.label, sizeof(w.label), "Gemini 5-Hour");
                        w.remaining = round(gem_min * 100.0);
                        w.used = 100.0 - w.remaining;
                        w.reset_at = gem_reset;
                        w.minutes = 300;
                        u_provider_add_window(p, &w);
                    }
                    if (has_cg) {
                        UsageWindow w;
                        memset(&w, 0, sizeof(w));
                        snprintf(w.label, sizeof(w.label), "Claude And GPT 5-Hour");
                        w.remaining = round(cg_min * 100.0);
                        w.used = 100.0 - w.remaining;
                        w.reset_at = cg_reset;
                        w.minutes = 300;
                        u_provider_add_window(p, &w);
                    }
                }
                yyjson_doc_free(doc);
            }
        }
        agy_rpc_response_free(&resp);
    }

    if (p->window_count == 0) {
        snprintf(p->quota_error, sizeof(p->quota_error),
                 "Open Antigravity on This Computer to Read Subscription Limits");
    } else {
        p->quota_at = unix_time_s();
        snprintf(p->quota_source, sizeof(p->quota_source), "Subscription");
    }
}

static bool u_str_has_non_ws(const char *s) {
    if (!s) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (!isspace(*p)) return true;
    }
    return false;
}

static bool u_grok_has_auth(const char *grok_root) {
    return grok_auth_configured(grok_root);
}

static bool u_is_regular_exec(const char *path) {
    if (!path || path[0] == '\0') return false;
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

static bool u_find_in_path(const char *name, char *out_path, size_t out_cap) {
    if (!name || name[0] == '\0' || !out_path || out_cap == 0u) return false;
    const char *path_env = getenv("PATH");
    if (!path_env || path_env[0] == '\0') return false;
    const char *p = path_env;
#ifdef _WIN32
    static const char *const kExts[] = {"", ".exe", ".cmd", ".bat"};
    while (*p != '\0') {
        const char *sep = strchr(p, ';');
        size_t dlen = sep ? (size_t)(sep - p) : strlen(p);
        while (dlen > 0u && (p[dlen - 1u] == '\\' || p[dlen - 1u] == '/')) dlen--;
        if (dlen > 0u && dlen + strlen(name) + 8u < out_cap) {
            for (size_t ei = 0u; ei < sizeof(kExts) / sizeof(kExts[0]); ei++) {
                char cand[PATH_MAX];
                int n = snprintf(cand, sizeof(cand), "%.*s\\%s%s", (int)dlen, p, name, kExts[ei]);
                if (n > 0 && (size_t)n < sizeof(cand) && u_is_regular_exec(cand)) {
                    snprintf(out_path, out_cap, "%s", cand);
                    return true;
                }
            }
        }
        if (!sep) break;
        p = sep + 1;
    }
#else
    while (*p != '\0') {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        if (dlen > 0u && dlen + strlen(name) + 2u < out_cap) {
            char cand[PATH_MAX];
            int n = snprintf(cand, sizeof(cand), "%.*s/%s", (int)dlen, p, name);
            if (n > 0 && (size_t)n < sizeof(cand) && u_is_regular_exec(cand)) {
                snprintf(out_path, out_cap, "%s", cand);
                return true;
            }
        }
        if (!colon) break;
        p = colon + 1;
    }
#endif
    return false;
}

static bool u_find_grok_binary(const char *home_dir, const char *grok_root,
                               char *out_path, size_t out_cap) {
    if (!out_path || out_cap == 0u) return false;
    out_path[0] = '\0';

    const char *env_bin = getenv("GROK_BIN");
    if (u_str_has_non_ws(env_bin)) {
        if (strchr(env_bin, '/') != NULL
#ifdef _WIN32
            || strchr(env_bin, '\\') != NULL
#endif
        ) {
            if (u_is_regular_exec(env_bin)) {
                snprintf(out_path, out_cap, "%s", env_bin);
                return true;
            }
        } else if (u_find_in_path(env_bin, out_path, out_cap)) {
            return true;
        }
    }
    if (u_find_in_path("grok", out_path, out_cap)) {
        return true;
    }
    if (home_dir && home_dir[0] != '\0') {
#ifdef _WIN32
        snprintf(out_path, out_cap, "%s\\.local\\bin\\grok.exe", home_dir);
        if (u_is_regular_exec(out_path)) return true;
        snprintf(out_path, out_cap, "%s\\.grok\\bin\\grok.exe", home_dir);
        if (u_is_regular_exec(out_path)) return true;
#else
        snprintf(out_path, out_cap, "%s/.local/bin/grok", home_dir);
        if (u_is_regular_exec(out_path)) return true;
        snprintf(out_path, out_cap, "%s/.grok/bin/grok", home_dir);
        if (u_is_regular_exec(out_path)) return true;
#endif
    }
    if (grok_root && grok_root[0] != '\0') {
        snprintf(out_path, out_cap, "%s/bin/grok", grok_root);
        if (u_is_regular_exec(out_path)) return true;
    }
    static const char *const kStdPaths[] = {
        "/opt/homebrew/bin/grok",
        "/usr/local/bin/grok",
        "/usr/bin/grok",
    };
    for (size_t i = 0u; i < sizeof(kStdPaths) / sizeof(kStdPaths[0]); i++) {
        if (u_is_regular_exec(kStdPaths[i])) {
            snprintf(out_path, out_cap, "%s", kStdPaths[i]);
            return true;
        }
    }
    out_path[0] = '\0';
    return false;
}

static bool u_grok_looks_like_auth_err(const char *text) {
    if (!text || text[0] == '\0') return false;
    static const char *const kNeedles[] = {
        "sign in", "signed in", "not logged in", "log in", "login",
        "unauthenticated", "unauthorized", "authentication", "cached_token",
        "no auth", "auth.json", "expired", "credentials", "oauth",
    };
    for (size_t i = 0u; i < sizeof(kNeedles) / sizeof(kNeedles[0]); i++) {
        if (strcasestr(text, kNeedles[i]) != NULL) return true;
    }
    return false;
}

static char **u_grok_clone_env_with_home(const char *grok_root) {
    size_t count = 0u;
    if (environ) {
        while (environ[count] != NULL) count++;
    }
    char **envp = (char **)calloc(count + 2u, sizeof(char *));
    if (!envp) return NULL;

    size_t out_i = 0u;
    bool replaced = false;
    bool has_root = (grok_root && grok_root[0] != '\0');
    for (size_t i = 0u; i < count; i++) {
        const char *entry = environ[i];
        const char *eq = strchr(entry, '=');
        if (has_root && eq && (size_t)(eq - entry) == 9u && strncasecmp(entry, "GROK_HOME", 9u) == 0) {
            if (!replaced) {
                size_t elen = 10u + strlen(grok_root) + 1u;
                char *kv = (char *)malloc(elen);
                if (!kv) {
                    for (size_t j = 0u; j < out_i; j++) free(envp[j]);
                    free(envp);
                    return NULL;
                }
                snprintf(kv, elen, "GROK_HOME=%s", grok_root);
                envp[out_i++] = kv;
                replaced = true;
            }
            continue;
        }
        char *dup = u_strdup(entry);
        if (!dup) {
            for (size_t j = 0u; j < out_i; j++) free(envp[j]);
            free(envp);
            return NULL;
        }
        envp[out_i++] = dup;
    }
    if (has_root && !replaced) {
        size_t elen = 10u + strlen(grok_root) + 1u;
        char *kv = (char *)malloc(elen);
        if (!kv) {
            for (size_t j = 0u; j < out_i; j++) free(envp[j]);
            free(envp);
            return NULL;
        }
        snprintf(kv, elen, "GROK_HOME=%s", grok_root);
        envp[out_i++] = kv;
    }
    envp[out_i] = NULL;
    return envp;
}

static void u_grok_free_env(char **envp) {
    if (!envp) return;
    for (size_t i = 0u; envp[i] != NULL; i++) {
        free(envp[i]);
    }
    free(envp);
}

static bool u_grok_rpc_id_matches(yyjson_val *id_val, int want) {
    if (!id_val || yyjson_is_null(id_val)) return false;
    if (yyjson_is_sint(id_val)) return yyjson_get_sint(id_val) == (int64_t)want;
    if (yyjson_is_uint(id_val)) return yyjson_get_uint(id_val) == (uint64_t)want;
    if (yyjson_is_str(id_val)) {
        const char *s = yyjson_get_str(id_val);
        if (!s) return false;
        while (*s && isspace((unsigned char)*s)) s++;
        if (*s == '\0') return false;
        char *endp = NULL;
        long v = strtol(s, &endp, 10);
        if (endp == s) return false;
        while (*endp && isspace((unsigned char)*endp)) endp++;
        return *endp == '\0' && v == (long)want;
    }
    return false;
}

static bool u_grok_write_all(int fd, const char *data, size_t len) {
    size_t written = 0u;
    while (written < len) {
        ssize_t w = write(fd, data + written, len - written);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        written += (size_t)w;
    }
    return true;
}

static yyjson_doc *u_grok_rpc_step(
    UsageManager *um,
    int in_fd,
    int out_fd,
    int err_fd,
    uint64_t deadline_ms,
    int req_id,
    const char *req_line,
    StrBuf *out_accum,
    StrBuf *err_accum,
    bool *out_timed_out,
    bool *out_eof
) {
    *out_timed_out = false;
    *out_eof = false;
    if (!u_grok_write_all(in_fd, req_line, strlen(req_line))) {
        *out_eof = true;
        return NULL;
    }

    char tmp[8192];
    bool stdout_closed = false;
    bool stderr_closed = (err_fd < 0);
    bool drop_until_nl = false;

    for (;;) {
        /* Scan any complete lines already buffered in out_accum. */
        while (out_accum->len > 0u) {
            char *nl = (char *)memchr(out_accum->data, '\n', out_accum->len);
            if (!nl) {
                if (out_accum->len > 4u * 1024u * 1024u) {
                    /* Discard oversized line prefix until its terminating newline arrives. */
                    drop_until_nl = true;
                    out_accum->len = 0u;
                    out_accum->data[0] = '\0';
                }
                break;
            }
            size_t line_len = (size_t)(nl - out_accum->data);
            size_t consume = line_len + 1u;
            yyjson_doc *found = NULL;
            if (drop_until_nl) {
                drop_until_nl = false;
            } else {
                const char *start = out_accum->data;
                size_t trim_len = line_len;
                while (trim_len > 0u && isspace((unsigned char)start[0])) {
                    start++;
                    trim_len--;
                }
                while (trim_len > 0u && isspace((unsigned char)start[trim_len - 1u])) {
                    trim_len--;
                }
                if (trim_len > 0u && start[0] == '{') {
                    yyjson_doc *d = yyjson_read(start, trim_len, 0);
                    if (d) {
                        yyjson_val *r = yyjson_doc_get_root(d);
                        const char *meth = u_get_str(r, "method", NULL);
                        if (yyjson_is_obj(r) && meth[0] == '\0' &&
                            u_grok_rpc_id_matches(yyjson_obj_get(r, "id"), req_id)) {
                            found = d;
                        } else {
                            yyjson_doc_free(d);
                        }
                    }
                }
            }

            size_t rem = out_accum->len - consume;
            if (rem > 0u) {
                memmove(out_accum->data, out_accum->data + consume, rem);
            }
            out_accum->len = rem;
            out_accum->data[rem] = '\0';

            if (found) {
                return found;
            }
        }

        if (stdout_closed) {
            *out_eof = true;
            return NULL;
        }
        if (u_is_stopping(um)) {
            *out_timed_out = true;
            return NULL;
        }
        uint64_t now_ms = monotonic_ms();
        if (now_ms >= deadline_ms) {
            *out_timed_out = true;
            return NULL;
        }
        int wait_ms = (int)(deadline_ms - now_ms);
        if (wait_ms > 150) wait_ms = 150;

        struct pollfd pfds[2];
        nfds_t nfds = 0u;
        pfds[nfds].fd = out_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
        int err_idx = -1;
        if (!stderr_closed && err_fd >= 0) {
            err_idx = (int)nfds;
            pfds[nfds].fd = err_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int pr = poll(pfds, nfds, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            *out_eof = true;
            return NULL;
        }
        if (pr == 0) continue;

        if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t en = read(err_fd, tmp, sizeof(tmp));
            if (en > 0) {
                if (err_accum->len < 65536u) {
                    size_t take = (size_t)en;
                    if (err_accum->len + take > 65536u) take = 65536u - err_accum->len;
                    (void)strbuf_append(err_accum, tmp, take);
                }
            } else if (en == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                stderr_closed = true;
            }
        }

        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(out_fd, tmp, sizeof(tmp));
            if (n > 0) {
                if (out_accum->len + (size_t)n <= 4u * 1024u * 1024u + 65536u) {
                    (void)strbuf_append(out_accum, tmp, (size_t)n);
                }
            } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                stdout_closed = true;
            }
        }
    }
}

static void u_grok_reap_child(pid_t pid) {
    if (pid <= 0) return;
    int status = 0;
    for (int i = 0; i < 10; i++) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno == ECHILD)) return;
        struct timespec ts = {0, 25L * 1000L * 1000L};
        nanosleep(&ts, NULL);
    }
    (void)kill(-pid, SIGTERM);
    for (int i = 0; i < 10; i++) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid || (w < 0 && errno == ECHILD)) return;
        struct timespec ts = {0, 25L * 1000L * 1000L};
        nanosleep(&ts, NULL);
    }
    (void)kill(-pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
}

/* err_kind: 0=OK, 1=timeout, 2=not_signed_in, 3=generic */
static bool u_grok_run_billing_rpc(
    UsageManager *um,
    const char *bin,
    const char *grok_root,
    yyjson_doc **out_billing_doc,
    char *out_auth_tier,
    size_t tier_cap,
    int *out_err_kind
) {
    *out_billing_doc = NULL;
    if (out_auth_tier && tier_cap > 0u) out_auth_tier[0] = '\0';
    *out_err_kind = 3;

    /* Defense-in-depth auth guard right before spawning any subprocess. */
    if (!u_grok_has_auth(grok_root)) {
        *out_err_kind = 2;
        return false;
    }

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (pipe(in_pipe) != 0) return false;
    if (pipe(out_pipe) != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        return false;
    }
    if (pipe(err_pipe) != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        return false;
    }
    (void)fcntl(in_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(in_pipe[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_pipe[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(err_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(err_pipe[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    (void)fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);

    char **envp = u_grok_clone_env_with_home(grok_root);
    if (!envp) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        return false;
    }

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in_pipe[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&fa, out_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, err_pipe[1], STDERR_FILENO);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);
    (void)posix_spawnattr_setpgroup(&attr, 0);

    char *argv[] = {
        (char *)bin,
        (char *)"agent",
        (char *)"--no-leader",
        (char *)"stdio",
        NULL
    };
    pid_t pid = -1;
    int rc = posix_spawn(&pid, bin, &fa, &attr, argv, envp);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    u_grok_free_env(envp);

    close(in_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[1]);

    if (rc != 0 || pid <= 0) {
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(err_pipe[0]);
        return false;
    }

    StrBuf out_accum;
    StrBuf err_accum;
    strbuf_init(&out_accum);
    strbuf_init(&err_accum);

    uint64_t deadline_ms = monotonic_ms() + 10000u;
    bool timed_out = false;
    bool hit_eof = false;
    bool ok = false;

    const char *init_req =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":1,\"clientInfo\":{\"name\":\"fastcontrol\","
        "\"version\":\"0.2.35\"},\"clientCapabilities\":{}}}\n";
    char auth_method[64];
    snprintf(auth_method, sizeof(auth_method), "cached_token");

    yyjson_doc *d1 = u_grok_rpc_step(um, in_pipe[1], out_pipe[0], err_pipe[0],
                                     deadline_ms, 1, init_req, &out_accum, &err_accum,
                                     &timed_out, &hit_eof);
    if (!d1) {
        if (timed_out) {
            *out_err_kind = 1;
        } else if (err_accum.data && u_grok_looks_like_auth_err(err_accum.data)) {
            *out_err_kind = 2;
        }
        goto cleanup;
    }
    yyjson_val *r1 = yyjson_doc_get_root(d1);
    yyjson_val *err1 = yyjson_obj_get(r1, "error");
    if (err1 && yyjson_is_obj(err1)) {
        const char *emsg = u_get_str(err1, "message", NULL);
        *out_err_kind = u_grok_looks_like_auth_err(emsg) ? 2 : 3;
        yyjson_doc_free(d1);
        goto cleanup;
    }
    yyjson_val *res1 = yyjson_obj_get(r1, "result");
    yyjson_val *meta1 = yyjson_is_obj(res1) ? yyjson_obj_get(res1, "_meta") : NULL;
    const char *def_auth = u_get_str(meta1, "defaultAuthMethodId", NULL);
    if (def_auth[0] != '\0') {
        snprintf(auth_method, sizeof(auth_method), "%s", def_auth);
    }
    yyjson_doc_free(d1);

    yyjson_mut_doc *adoc_req = yyjson_mut_doc_new(NULL);
    if (!adoc_req) goto cleanup;
    yyjson_mut_val *aroot = yyjson_mut_obj(adoc_req);
    yyjson_mut_doc_set_root(adoc_req, aroot);
    yyjson_mut_obj_add_str(adoc_req, aroot, "jsonrpc", "2.0");
    yyjson_mut_obj_add_int(adoc_req, aroot, "id", 2);
    yyjson_mut_obj_add_str(adoc_req, aroot, "method", "authenticate");
    yyjson_mut_val *aparams = yyjson_mut_obj(adoc_req);
    yyjson_mut_obj_add_strcpy(adoc_req, aparams, "methodId", auth_method);
    yyjson_mut_obj_add_val(adoc_req, aroot, "params", aparams);
    size_t alen = 0u;
    char *auth_json = yyjson_mut_to_str(adoc_req, &alen);
    yyjson_mut_doc_free(adoc_req);
    if (!auth_json) goto cleanup;
    StrBuf auth_line;
    strbuf_init(&auth_line);
    bool aok = strbuf_append(&auth_line, auth_json, alen) && strbuf_append(&auth_line, "\n", 1u);
    free(auth_json);
    if (!aok) {
        strbuf_free(&auth_line);
        goto cleanup;
    }
    yyjson_doc *d2 = u_grok_rpc_step(um, in_pipe[1], out_pipe[0], err_pipe[0],
                                     deadline_ms, 2, auth_line.data, &out_accum, &err_accum,
                                     &timed_out, &hit_eof);
    strbuf_free(&auth_line);
    if (!d2) {
        if (timed_out) {
            *out_err_kind = 1;
        } else if (err_accum.data && u_grok_looks_like_auth_err(err_accum.data)) {
            *out_err_kind = 2;
        }
        goto cleanup;
    }
    yyjson_val *r2 = yyjson_doc_get_root(d2);
    yyjson_val *err2 = yyjson_obj_get(r2, "error");
    if (err2 && yyjson_is_obj(err2)) {
        *out_err_kind = 2;
        yyjson_doc_free(d2);
        goto cleanup;
    }
    yyjson_val *res2 = yyjson_obj_get(r2, "result");
    yyjson_val *meta2 = yyjson_is_obj(res2) ? yyjson_obj_get(res2, "_meta") : NULL;
    const char *tier_s = u_get_str(meta2, "subscription_tier", NULL);
    if (tier_s[0] == '\0') tier_s = u_get_str(meta2, "subscriptionTier", NULL);
    if (tier_s[0] == '\0') tier_s = u_get_str(res2, "subscription_tier", NULL);
    if (tier_s[0] == '\0') tier_s = u_get_str(res2, "subscriptionTier", NULL);
    if (tier_s[0] != '\0' && out_auth_tier && tier_cap > 0u) {
        snprintf(out_auth_tier, tier_cap, "%s", tier_s);
    }
    yyjson_doc_free(d2);

    const char *bill_req =
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"_x.ai/billing\",\"params\":{}}\n";
    yyjson_doc *d3 = u_grok_rpc_step(um, in_pipe[1], out_pipe[0], err_pipe[0],
                                     deadline_ms, 3, bill_req, &out_accum, &err_accum,
                                     &timed_out, &hit_eof);
    if (!d3) {
        if (timed_out) {
            *out_err_kind = 1;
        } else if (err_accum.data && u_grok_looks_like_auth_err(err_accum.data)) {
            *out_err_kind = 2;
        }
        goto cleanup;
    }
    yyjson_val *r3 = yyjson_doc_get_root(d3);
    yyjson_val *err3 = yyjson_obj_get(r3, "error");
    if (err3 && yyjson_is_obj(err3)) {
        const char *emsg = u_get_str(err3, "message", NULL);
        *out_err_kind = u_grok_looks_like_auth_err(emsg) ? 2 : 3;
        yyjson_doc_free(d3);
        goto cleanup;
    }
    yyjson_val *res3 = yyjson_obj_get(r3, "result");
    if (!res3 || !yyjson_is_obj(res3)) {
        *out_err_kind = 3;
        yyjson_doc_free(d3);
        goto cleanup;
    }
    *out_billing_doc = d3;
    *out_err_kind = 0;
    ok = true;

cleanup:
    close(in_pipe[1]);
    close(out_pipe[0]);
    close(err_pipe[0]);
    u_grok_reap_child(pid);
    strbuf_free(&out_accum);
    strbuf_free(&err_accum);
    return ok;
}

static void u_grok_quota_period_label(const char *period_type, int64_t start_unix,
                                      int64_t end_unix, char *out_label, size_t label_cap,
                                      int64_t *out_minutes) {
    if (period_type && period_type[0] != '\0') {
        if (strcasestr(period_type, "WEEKLY") != NULL || strcasestr(period_type, "WEEK") != NULL) {
            snprintf(out_label, label_cap, "Weekly");
            *out_minutes = 10080;
            return;
        }
        if (strcasestr(period_type, "MONTHLY") != NULL || strcasestr(period_type, "MONTH") != NULL) {
            snprintf(out_label, label_cap, "Monthly");
            *out_minutes = 43200;
            return;
        }
        if (strcasestr(period_type, "DAILY") != NULL || strcasestr(period_type, "DAY") != NULL) {
            snprintf(out_label, label_cap, "Daily");
            *out_minutes = 1440;
            return;
        }
        if (strcasestr(period_type, "HOURLY") != NULL || strcasestr(period_type, "HOUR") != NULL) {
            snprintf(out_label, label_cap, "Hourly");
            *out_minutes = 60;
            return;
        }
    }
    if (start_unix > 0 && end_unix > start_unix) {
        int64_t minutes = (end_unix - start_unix) / 60;
        if (minutes >= 38880) {
            snprintf(out_label, label_cap, "Monthly");
            *out_minutes = minutes;
            return;
        }
        if (minutes >= 8640 && minutes <= 11520) {
            snprintf(out_label, label_cap, "Weekly");
            *out_minutes = minutes;
            return;
        }
        if (minutes >= 1200 && minutes <= 1680) {
            snprintf(out_label, label_cap, "Daily");
            *out_minutes = minutes;
            return;
        }
        if (minutes > 0) {
            if (minutes % 60 == 0) {
                snprintf(out_label, label_cap, "%" PRId64 "-Hour", minutes / 60);
            } else {
                snprintf(out_label, label_cap, "%" PRId64 "-Minute", minutes);
            }
            *out_minutes = minutes;
            return;
        }
    }
    snprintf(out_label, label_cap, "Weekly");
    *out_minutes = 10080;
}

static bool u_apply_grok_quota(ProviderUsage *p, yyjson_val *data, const char *fallback_plan) {
    if (!data || !yyjson_is_obj(data) || yyjson_obj_size(data) == 0u) {
        snprintf(p->quota_error, sizeof(p->quota_error),
                 "This Account Did Not Report Subscription Limit Windows");
        return false;
    }
    if (!yyjson_obj_get(data, "config")) {
        yyjson_val *inner = yyjson_obj_get(data, "result");
        if (inner && yyjson_is_obj(inner) && yyjson_obj_size(inner) > 0u) {
            data = inner;
        }
    }

    const char *plan = u_get_str(data, "subscription_tier", NULL);
    if (plan[0] == '\0') plan = u_get_str(data, "subscriptionTier", NULL);
    if (plan[0] == '\0' && fallback_plan) plan = fallback_plan;
    if (plan[0] != '\0') {
        snprintf(p->plan, sizeof(p->plan), "%s", plan);
    }

    yyjson_val *config = yyjson_obj_get(data, "config");
    double used = 0.0;
    if (!config || !yyjson_is_obj(config) ||
        !u_quota_number(yyjson_obj_get(config, "creditUsagePercent"), &used)) {
        snprintf(p->quota_error, sizeof(p->quota_error),
                 "This Account Did Not Report Subscription Limit Windows");
        return false;
    }
    if (used < 0.0) used = 0.0;
    if (used > 100.0) used = 100.0;
    double remaining = round((100.0 - used) * 10000.0) / 10000.0;
    if (remaining < 0.0) remaining = 0.0;
    if (remaining > 100.0) remaining = 100.0;

    yyjson_val *period = yyjson_obj_get(config, "currentPeriod");
    size_t slen = 0u, elen = 0u;
    const char *start_s = u_get_str(period, "start", &slen);
    const char *end_s = u_get_str(period, "end", &elen);
    UsageTs sts = u_parse_rfc3339(start_s, slen);
    UsageTs ets = u_parse_rfc3339(end_s, elen);
    int64_t start_unix = sts.valid ? sts.sec : 0;
    int64_t end_unix = ets.valid ? ets.sec : 0;
    int64_t reset_at = end_unix;
    if (reset_at == 0) {
        size_t blen = 0u;
        const char *bend_s = u_get_str(config, "billingPeriodEnd", &blen);
        UsageTs bts = u_parse_rfc3339(bend_s, blen);
        if (bts.valid) reset_at = bts.sec;
    }

    UsageWindow w;
    memset(&w, 0, sizeof(w));
    u_grok_quota_period_label(u_get_str(period, "type", NULL), start_unix, end_unix,
                              w.label, sizeof(w.label), &w.minutes);
    w.used = used;
    w.remaining = remaining;
    w.reset_at = reset_at;
    u_provider_add_window(p, &w);

    yyjson_val *prepaid = yyjson_obj_get(config, "prepaidBalance");
    if (prepaid && yyjson_is_obj(prepaid)) {
        double val = 0.0;
        if (u_quota_number(yyjson_obj_get(prepaid, "val"), &val) && val > 0.0) {
            p->has_credits = true;
            p->credits = val;
        }
    }
    p->quota_at = unix_time_s();
    snprintf(p->quota_source, sizeof(p->quota_source), "Subscription");
    return true;
}

static void u_fetch_grok_quota(UsageManager *um, ProviderUsage *p) {
    p->provider = "grok";
    char grok_root[PATH_MAX];
    u_usage_root(um->home_dir, 3, grok_root, sizeof(grok_root));

    char bin[PATH_MAX];
    if (!u_find_grok_binary(um->home_dir, grok_root, bin, sizeof(bin))) {
        snprintf(p->quota_error, sizeof(p->quota_error), "Grok CLI Not Installed");
        return;
    }
    if (!u_grok_has_auth(grok_root)) {
        snprintf(p->quota_error, sizeof(p->quota_error), "Grok CLI Not Signed In");
        return;
    }

    yyjson_doc *bdoc = NULL;
    char auth_tier[128] = {0};
    int err_kind = 3;
    if (!u_grok_run_billing_rpc(um, bin, grok_root, &bdoc, auth_tier, sizeof(auth_tier), &err_kind)) {
        if (err_kind == 1) {
            snprintf(p->quota_error, sizeof(p->quota_error),
                     "Timed Out Reading Grok Subscription Limits");
        } else if (err_kind == 2) {
            snprintf(p->quota_error, sizeof(p->quota_error), "Grok CLI Not Signed In");
        } else {
            snprintf(p->quota_error, sizeof(p->quota_error),
                     "Could Not Read Grok Subscription Limits");
        }
        return;
    }
    yyjson_val *res = yyjson_obj_get(yyjson_doc_get_root(bdoc), "result");
    (void)u_apply_grok_quota(p, res, auth_tier);
    yyjson_doc_free(bdoc);
}

static void u_fetch_provider_quota(UsageManager *um, uint8_t prov, ProviderUsage *p) {
    memset(p, 0, sizeof(*p));
    if (prov == 2) {
        u_fetch_antigravity_quota(um, p);
        return;
    }
    if (prov == 3) {
        u_fetch_grok_quota(um, p);
        return;
    }
    p->provider = (prov == 1) ? "claude" : "codex";

    char root[PATH_MAX];
    u_usage_root(um->home_dir, prov, root, sizeof(root));

    if (prov == 0) {
        char auth_path[PATH_MAX];
        snprintf(auth_path, sizeof(auth_path), "%s/auth.json", root);
        yyjson_doc *auth_doc = u_read_json_file(auth_path);
        yyjson_val *tokens = auth_doc ? yyjson_obj_get(yyjson_doc_get_root(auth_doc), "tokens") : NULL;
        const char *access_tok = u_get_str(tokens, "access_token", NULL);
        const char *account_id = u_get_str(tokens, "account_id", NULL);

        if (!access_tok[0]) {
            snprintf(p->quota_error, sizeof(p->quota_error),
                     "Sign In to Codex on This Computer to Read Subscription Limits");
        } else {
            StrBuf hdrs;
            strbuf_init(&hdrs);
            strbuf_append_str(&hdrs, "Authorization: Bearer ");
            strbuf_append_str(&hdrs, access_tok);
            strbuf_append_str(&hdrs, "\nAccept: application/json\nUser-Agent: fastcontrol\n");
            if (account_id[0]) {
                strbuf_append_str(&hdrs, "ChatGPT-Account-Id: ");
                strbuf_append_str(&hdrs, account_id);
                strbuf_append_str(&hdrs, "\n");
            }
            char err_buf[256] = {0};
            yyjson_doc *qdoc = u_fetch_quota_json(um, "https://chatgpt.com/backend-api/wham/usage",
                                                  hdrs.data ? hdrs.data : "", err_buf, sizeof(err_buf));
            strbuf_free(&hdrs);
            if (!qdoc) {
                snprintf(p->quota_error, sizeof(p->quota_error), "%s", err_buf);
            } else {
                u_apply_codex_quota(p, yyjson_doc_get_root(qdoc));
                u_apply_plan_label(um->home_dir, p, account_id);
                yyjson_doc_free(qdoc);
                p->quota_at = unix_time_s();
                snprintf(p->quota_source, sizeof(p->quota_source), "Subscription");
            }
        }
        if (auth_doc) yyjson_doc_free(auth_doc);
        return;
    }

    char cred_path[PATH_MAX];
    snprintf(cred_path, sizeof(cred_path), "%s/.credentials.json", root);
    yyjson_doc *cred_doc = u_read_json_file(cred_path);
    yyjson_val *oauth = cred_doc ? yyjson_obj_get(yyjson_doc_get_root(cred_doc), "claudeAiOauth") : NULL;
    const char *access_tok = u_get_str(oauth, "accessToken", NULL);
    int64_t expires_at = u_token_int(oauth, "expiresAt");
    int64_t now_ms = unix_time_ms();

    yyjson_doc *kc_doc = NULL;
    if (!access_tok[0] || (expires_at > 0 && expires_at < now_ms)) {
        kc_doc = u_read_claude_keychain(um);
        if (kc_doc) {
            yyjson_val *kc_oauth = yyjson_obj_get(yyjson_doc_get_root(kc_doc), "claudeAiOauth");
            if (kc_oauth && yyjson_is_obj(kc_oauth)) {
                oauth = kc_oauth;
                access_tok = u_get_str(oauth, "accessToken", NULL);
                expires_at = u_token_int(oauth, "expiresAt");
            }
        }
    }

    const char *sub_type = u_get_str(oauth, "subscriptionType", NULL);
    const char *tier = u_get_str(oauth, "rateLimitTier", NULL);
    snprintf(p->plan, sizeof(p->plan), "%s", sub_type);
    if (strcmp(p->plan, "max") == 0) {
        if (strcasestr(tier, "20x") != NULL) {
            snprintf(p->plan, sizeof(p->plan), "Max 20X");
        } else if (strcasestr(tier, "5x") != NULL) {
            snprintf(p->plan, sizeof(p->plan), "Max 5X");
        }
    }

    if (!access_tok[0]) {
        snprintf(p->quota_error, sizeof(p->quota_error),
                 "Sign In to Claude Code on This Computer to Read Subscription Limits");
    } else if (expires_at > 0 && expires_at < now_ms) {
        snprintf(p->quota_error, sizeof(p->quota_error),
                 "Claude Sign-In Has Expired. Open Claude Code on This Computer to Refresh It");
    } else {
        StrBuf hdrs;
        strbuf_init(&hdrs);
        strbuf_append_str(&hdrs, "Authorization: Bearer ");
        strbuf_append_str(&hdrs, access_tok);
        strbuf_append_str(&hdrs,
                          "\nAccept: application/json\nanthropic-beta: oauth-2025-04-20\nUser-Agent: claude-code/2.1.0\n");
        char err_buf[256] = {0};
        yyjson_doc *qdoc = u_fetch_quota_json(um, "https://api.anthropic.com/api/oauth/usage",
                                              hdrs.data ? hdrs.data : "", err_buf, sizeof(err_buf));
        strbuf_free(&hdrs);
        if (!qdoc) {
            snprintf(p->quota_error, sizeof(p->quota_error), "%s", err_buf);
        } else {
            u_apply_claude_quota(p, yyjson_doc_get_root(qdoc));
            yyjson_doc_free(qdoc);
            p->quota_at = unix_time_s();
            snprintf(p->quota_source, sizeof(p->quota_source), "Subscription");
        }
    }

    if (cred_doc) yyjson_doc_free(cred_doc);
    if (kc_doc) yyjson_doc_free(kc_doc);
}

/* --- Serialization via yyjson (exact usage.go schema) --- */

static void u_serialize_totals(yyjson_mut_doc *doc, yyjson_mut_val *obj, const UsageTotals *u) {
    yyjson_mut_obj_add_sint(doc, obj, "tokens", u->tokens);
    yyjson_mut_obj_add_sint(doc, obj, "input", u->input);
    yyjson_mut_obj_add_sint(doc, obj, "cached", u->cached);
    yyjson_mut_obj_add_sint(doc, obj, "writes", u->writes);
    yyjson_mut_obj_add_sint(doc, obj, "output", u->output);
    yyjson_mut_obj_add_sint(doc, obj, "requests", u->requests);
    if (u->has_cost) {
        yyjson_mut_obj_add_real(doc, obj, "costUsd", u->cost);
    } else {
        yyjson_mut_obj_add_null(doc, obj, "costUsd");
    }
    if (u->unpriced > 0) {
        yyjson_mut_obj_add_sint(doc, obj, "unpricedTokens", u->unpriced);
    }
}

static yyjson_mut_val *u_serialize_provider(yyjson_mut_doc *doc, const ProviderUsage *p) {
    yyjson_mut_val *obj = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, obj, "provider", p->provider ? p->provider : "");
    if (p->quota_loading) yyjson_mut_obj_add_bool(doc, obj, "quotaLoading", true);
    if (p->local_loading) yyjson_mut_obj_add_bool(doc, obj, "localLoading", true);
    if (p->local_at != 0) yyjson_mut_obj_add_sint(doc, obj, "localAt", p->local_at);
    if (p->plan[0] != '\0') yyjson_mut_obj_add_strcpy(doc, obj, "plan", p->plan);

    yyjson_mut_val *wins = yyjson_mut_arr(doc);
    for (size_t i = 0; i < p->window_count; i++) {
        const UsageWindow *w = &p->windows[i];
        yyjson_mut_val *wo = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, wo, "label", w->label);
        yyjson_mut_obj_add_real(doc, wo, "remaining", w->remaining);
        yyjson_mut_obj_add_real(doc, wo, "used", w->used);
        if (w->reset_at != 0) yyjson_mut_obj_add_sint(doc, wo, "resetAt", w->reset_at);
        if (w->minutes != 0) yyjson_mut_obj_add_sint(doc, wo, "minutes", w->minutes);
        yyjson_mut_arr_append(wins, wo);
    }
    yyjson_mut_obj_add_val(doc, obj, "windows", wins);

    if (p->quota_error[0] != '\0') yyjson_mut_obj_add_strcpy(doc, obj, "quotaError", p->quota_error);
    if (p->quota_source[0] != '\0') yyjson_mut_obj_add_strcpy(doc, obj, "quotaSource", p->quota_source);
    if (p->quota_at != 0) yyjson_mut_obj_add_sint(doc, obj, "quotaAt", p->quota_at);
    if (p->has_credits) yyjson_mut_obj_add_real(doc, obj, "credits", p->credits);
    if (p->has_reset_credits) yyjson_mut_obj_add_sint(doc, obj, "resetCredits", p->reset_credits);

    yyjson_mut_val *today_obj = yyjson_mut_obj(doc);
    u_serialize_totals(doc, today_obj, &p->today);
    yyjson_mut_obj_add_val(doc, obj, "today", today_obj);

    yyjson_mut_val *d30_obj = yyjson_mut_obj(doc);
    u_serialize_totals(doc, d30_obj, &p->days30);
    yyjson_mut_obj_add_val(doc, obj, "days30", d30_obj);

    yyjson_mut_val *mods = yyjson_mut_arr(doc);
    for (size_t i = 0; i < p->model_count; i++) {
        const UsageModel *m = &p->models[i];
        yyjson_mut_val *mo = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strcpy(doc, mo, "model", m->model ? m->model : "");
        u_serialize_totals(doc, mo, &m->totals);
        yyjson_mut_arr_append(mods, mo);
    }
    yyjson_mut_obj_add_val(doc, obj, "models", mods);

    if (p->local_error[0] != '\0') yyjson_mut_obj_add_strcpy(doc, obj, "localError", p->local_error);
    if (p->skipped != 0) yyjson_mut_obj_add_int(doc, obj, "skipped", p->skipped);
    return obj;
}

static char *u_serialize_report(const UsageReport *r, size_t *out_len) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    if (r->refreshing) yyjson_mut_obj_add_bool(doc, root, "refreshing", true);
    yyjson_mut_obj_add_strcpy(doc, root, "host", r->host);
    yyjson_mut_obj_add_strcpy(doc, root, "day", r->day);
    yyjson_mut_obj_add_strcpy(doc, root, "zone", r->zone);
    yyjson_mut_obj_add_sint(doc, root, "updatedAt", r->updated_at);

    yyjson_mut_val *provs = yyjson_mut_arr(doc);
    size_t n = r->provider_count > USAGE_PROVIDER_COUNT ? USAGE_PROVIDER_COUNT : r->provider_count;
    for (size_t i = 0; i < n; i++) {
        yyjson_mut_arr_append(provs, u_serialize_provider(doc, &r->providers[i]));
    }
    yyjson_mut_obj_add_val(doc, root, "providers", provs);

    char *s = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    return s;
}

/* --- Local-only disk cache (~/.fastcontrol/usage-cache.json) --- */

static void u_cache_path(const UsageManager *um, char *out, size_t cap) {
    snprintf(out, cap, "%s/.fastcontrol/usage-cache-v2.json", um->home_dir);
}

static void u_strip_quota_for_cache(UsageReport *copy, bool zero_timestamps) {
    copy->refreshing = false;
    if (zero_timestamps) {
        copy->updated_at = 0;
    }
    for (size_t i = 0; i < USAGE_PROVIDER_COUNT; i++) {
        ProviderUsage *p = &copy->providers[i];
        p->quota_loading = false;
        p->local_loading = false;
        if (zero_timestamps) {
            p->local_at = 0;
        }
        p->plan[0] = '\0';
        p->quota_error[0] = '\0';
        p->quota_source[0] = '\0';
        p->quota_at = 0;
        p->has_credits = false;
        p->has_reset_credits = false;
        free(p->windows);
        p->windows = NULL;
        p->window_count = 0;
        p->window_cap = 0;
    }
}

static bool u_compute_cache_sig(const UsageReport *src, uint64_t *out_hash, size_t *out_len) {
    UsageReport copy;
    memset(&copy, 0, sizeof(copy));
    u_report_copy(&copy, src);
    u_strip_quota_for_cache(&copy, true);
    size_t slen = 0u;
    char *sjson = u_serialize_report(&copy, &slen);
    u_report_free(&copy);
    if (!sjson) return false;
    *out_hash = u_fnv1a(sjson, slen);
    *out_len = slen;
    free(sjson);
    return true;
}

static void u_persist_local_cache(UsageManager *um, const UsageReport *src) {
    uint64_t sig_hash = 0u;
    size_t sig_len = 0u;
    if (u_compute_cache_sig(src, &sig_hash, &sig_len)) {
        pthread_mutex_lock(&um->mu);
        bool unchanged = (um->has_last_cache_sig &&
                          um->last_cache_hash == sig_hash &&
                          um->last_cache_len == sig_len);
        pthread_mutex_unlock(&um->mu);
        if (unchanged) {
            return;
        }
    }

    UsageReport copy;
    memset(&copy, 0, sizeof(copy));
    u_report_copy(&copy, src);
    u_strip_quota_for_cache(&copy, false);
    size_t jlen = 0;
    char *json = u_serialize_report(&copy, &jlen);
    u_report_free(&copy);
    if (!json) return;

    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/.fastcontrol", um->home_dir);
    (void)mkdir(dir, 0700);
    char path[PATH_MAX];
    u_cache_path(um, path, sizeof(path));
    bool wrote = write_file_atomic(path, json, jlen, 0600);
    free(json);
    if (wrote && sig_len > 0u) {
        pthread_mutex_lock(&um->mu);
        um->last_cache_hash = sig_hash;
        um->last_cache_len = sig_len;
        um->has_last_cache_sig = true;
        pthread_mutex_unlock(&um->mu);
    }
}

static void u_parse_cached_totals(yyjson_val *obj, UsageTotals *out) {
    memset(out, 0, sizeof(*out));
    if (!obj || !yyjson_is_obj(obj)) return;
    out->tokens = u_token_int(obj, "tokens");
    out->input = u_token_int(obj, "input");
    out->cached = u_token_int(obj, "cached");
    out->writes = u_token_int(obj, "writes");
    out->output = u_token_int(obj, "output");
    out->requests = u_token_int(obj, "requests");
    out->unpriced = u_token_int(obj, "unpricedTokens");
    yyjson_val *cv = yyjson_obj_get(obj, "costUsd");
    if (cv && yyjson_is_num(cv)) {
        out->has_cost = true;
        out->cost = yyjson_get_num(cv);
        out->priced = out->requests > 0 ? out->requests : 0;
    }
}

static void u_load_local_cache(UsageManager *um) {
    char path[PATH_MAX];
    u_cache_path(um, path, sizeof(path));
    yyjson_doc *doc = u_read_json_file(path);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return;
    }
    time_t now = time(NULL);
    UsageReport r;
    u_init_empty_report(&r, um->host_name, now);
    const char *host = u_get_str(root, "host", NULL);
    const char *day = u_get_str(root, "day", NULL);
    yyjson_val *provs = yyjson_obj_get(root, "providers");
    if (strcmp(host, r.host) != 0 || strcmp(day, r.day) != 0 ||
        !provs || !yyjson_is_arr(provs) ||
        yyjson_arr_size(provs) < 2 || yyjson_arr_size(provs) > USAGE_PROVIDER_COUNT) {
        yyjson_doc_free(doc);
        return;
    }

    r.updated_at = u_token_int(root, "updatedAt");
    size_t load_n = yyjson_arr_size(provs) < USAGE_PROVIDER_COUNT
        ? yyjson_arr_size(provs) : USAGE_PROVIDER_COUNT;
    static const char *const kExpect[USAGE_PROVIDER_COUNT] = {
        "codex", "claude", "antigravity", "grok"
    };
    for (size_t i = 0; i < load_n; i++) {
        yyjson_val *pv = yyjson_arr_get(provs, i);
        const char *expect = kExpect[i];
        if (!pv || !yyjson_is_obj(pv) || strcmp(u_get_str(pv, "provider", NULL), expect) != 0) {
            u_report_free(&r);
            yyjson_doc_free(doc);
            return;
        }
        ProviderUsage *p = &r.providers[i];
        p->local_at = u_token_int(pv, "localAt");
        p->skipped = (int)u_token_int(pv, "skipped");
        snprintf(p->local_error, sizeof(p->local_error), "%s", u_get_str(pv, "localError", NULL));
        u_parse_cached_totals(yyjson_obj_get(pv, "today"), &p->today);
        u_parse_cached_totals(yyjson_obj_get(pv, "days30"), &p->days30);
        yyjson_val *mods = yyjson_obj_get(pv, "models");
        if (mods && yyjson_is_arr(mods)) {
            size_t mc = yyjson_arr_size(mods);
            if (mc > 0) {
                p->models = (UsageModel *)calloc(mc, sizeof(UsageModel));
                if (p->models) {
                    p->model_count = mc;
                    for (size_t m = 0; m < mc; m++) {
                        yyjson_val *mv = yyjson_arr_get(mods, m);
                        p->models[m].model = u_strdup(u_get_str(mv, "model", NULL));
                        u_parse_cached_totals(mv, &p->models[m].totals);
                    }
                }
            }
        }
    }

    size_t jlen = 0;
    char *json = u_serialize_report(&r, &jlen);
    if (json) {
        u_report_copy(&um->cached_report, &r);
        um->has_cached_report = true;
        um->cached_json = json;
        um->cached_len = jlen;
        if (u_compute_cache_sig(&r, &um->last_cache_hash, &um->last_cache_len)) {
            um->has_last_cache_sig = true;
        }
    }
    u_report_free(&r);
    yyjson_doc_free(doc);
}

/* --- Quota worker & coalesced full refresh worker --- */

typedef struct QuotaTask {
    UsageManager *um;
    uint8_t prov;
} QuotaTask;

static void *u_quota_thread(void *arg) {
    QuotaTask *t = (QuotaTask *)arg;
    UsageManager *um = t->um;
    uint8_t prov = t->prov;
    free(t);

    ProviderUsage p;
    u_fetch_provider_quota(um, prov, &p);

    pthread_mutex_lock(&um->mu);
    u_provider_copy(&um->quotas[prov].data, &p);
    um->quotas[prov].has_data = true;
    um->quotas[prov].at_sec = unix_time_s();
    um->quotas[prov].running = false;
    um->active_threads--;
    pthread_cond_broadcast(&um->cv);
    pthread_mutex_unlock(&um->mu);

    u_provider_free(&p);
    return NULL;
}

static void u_ensure_quota_locked(UsageManager *um, uint8_t prov, bool refresh) {
    UsageQuotaSlot *slot = &um->quotas[prov];
    int64_t now_s = unix_time_s();
    if (!slot->running && !um->stopping &&
        (refresh || !slot->has_data || (now_s - slot->at_sec) >= USAGE_CACHE_TTL_SEC)) {
        QuotaTask *t = (QuotaTask *)malloc(sizeof(*t));
        if (!t) return;
        t->um = um;
        t->prov = prov;
        slot->running = true;
        um->active_threads++;
        pthread_t tid;
        if (pthread_create(&tid, NULL, u_quota_thread, t) == 0) {
            pthread_detach(tid);
        } else {
            slot->running = false;
            um->active_threads--;
            free(t);
        }
    }
}

typedef struct FullRefreshTask {
    UsageManager *um;
    bool refresh;
} FullRefreshTask;

static void u_merge_local_into(ProviderUsage *dst, const ProviderUsage *local) {
    dst->today = local->today;
    dst->days30 = local->days30;
    if (dst->models) {
        for (size_t i = 0; i < dst->model_count; i++) free(dst->models[i].model);
        free(dst->models);
    }
    dst->models = NULL;
    dst->model_count = 0;
    if (local->model_count > 0 && local->models) {
        dst->models = (UsageModel *)calloc(local->model_count, sizeof(UsageModel));
        if (dst->models) {
            dst->model_count = local->model_count;
            for (size_t i = 0; i < local->model_count; i++) {
                dst->models[i] = local->models[i];
                dst->models[i].model = u_strdup(local->models[i].model);
            }
        }
    }
    snprintf(dst->local_error, sizeof(dst->local_error), "%s", local->local_error);
    dst->skipped = local->skipped;
    dst->local_at = local->local_at;
    dst->local_loading = false;
}

static void u_merge_quota_into(ProviderUsage *dst, const ProviderUsage *quota) {
    snprintf(dst->plan, sizeof(dst->plan), "%s", quota->plan);
    free(dst->windows);
    dst->windows = NULL;
    dst->window_count = 0;
    dst->window_cap = 0;
    if (quota->window_count > 0 && quota->windows) {
        dst->windows = (UsageWindow *)malloc(quota->window_count * sizeof(UsageWindow));
        if (dst->windows) {
            memcpy(dst->windows, quota->windows, quota->window_count * sizeof(UsageWindow));
            dst->window_count = quota->window_count;
            dst->window_cap = quota->window_count;
        }
    }
    snprintf(dst->quota_error, sizeof(dst->quota_error), "%s", quota->quota_error);
    snprintf(dst->quota_source, sizeof(dst->quota_source), "%s", quota->quota_source);
    dst->quota_at = quota->quota_at;
    dst->has_credits = quota->has_credits;
    dst->credits = quota->credits;
    dst->has_reset_credits = quota->has_reset_credits;
    dst->reset_credits = quota->reset_credits;
    dst->quota_loading = false;
}

static void u_publish_report_locked(UsageManager *um, const UsageReport *r) {
    size_t len = 0;
    char *json = u_serialize_report(r, &len);
    if (!json) return;
    u_report_copy(&um->cached_report, r);
    um->has_cached_report = true;
    free(um->cached_json);
    um->cached_json = json;
    um->cached_len = len;
}

static void *u_full_refresh_thread(void *arg) {
    FullRefreshTask *task = (FullRefreshTask *)arg;
    UsageManager *um = task->um;
    bool refresh = task->refresh;
    free(task);

    time_t now = time(NULL);

    pthread_mutex_lock(&um->mu);
    for (uint8_t i = 0; i < USAGE_PROVIDER_COUNT; i++) {
        u_ensure_quota_locked(um, i, refresh);
    }
    pthread_mutex_unlock(&um->mu);

    UsageReport locals;
    memset(&locals, 0, sizeof(locals));
    u_collect_local(um, now, &locals);

    pthread_mutex_lock(&um->mu);
    UsageReport working;
    memset(&working, 0, sizeof(working));
    if (um->has_cached_report) {
        u_report_copy(&working, &um->cached_report);
    } else {
        u_init_empty_report(&working, um->host_name, now);
    }
    working.provider_count = USAGE_PROVIDER_COUNT;
    working.providers[2].provider = "antigravity";
    working.providers[3].provider = "grok";
    for (uint8_t i = 0; i < USAGE_PROVIDER_COUNT; i++) {
        u_merge_local_into(&working.providers[i], &locals.providers[i]);
    }
    for (uint8_t i = 0; i < USAGE_PROVIDER_COUNT; i++) {
        if (!um->quotas[i].running && um->quotas[i].has_data) {
            u_merge_quota_into(&working.providers[i], &um->quotas[i].data);
        }
    }
    working.updated_at = unix_time_s();
    working.refreshing = (um->quotas[0].running || um->quotas[1].running ||
                          um->quotas[2].running || um->quotas[3].running);
    u_publish_report_locked(um, &working);

    while (!um->stopping && (um->quotas[0].running || um->quotas[1].running ||
                             um->quotas[2].running || um->quotas[3].running)) {
        pthread_cond_wait(&um->cv, &um->mu);
    }

    for (uint8_t i = 0; i < USAGE_PROVIDER_COUNT; i++) {
        if (um->quotas[i].has_data) {
            u_merge_quota_into(&working.providers[i], &um->quotas[i].data);
        } else {
            working.providers[i].quota_loading = false;
        }
    }
    working.refreshing = false;
    working.updated_at = unix_time_s();
    u_publish_report_locked(um, &working);

    UsageReport persist_copy;
    memset(&persist_copy, 0, sizeof(persist_copy));
    u_report_copy(&persist_copy, &working);

    bool stopping = um->stopping;
    um->cached_at_sec = unix_time_s();
    um->job_running = false;
    um->job_seq++;
    pthread_cond_broadcast(&um->cv);
    pthread_mutex_unlock(&um->mu);

    if (!stopping) {
        u_persist_local_cache(um, &persist_copy);
    }
    u_report_free(&persist_copy);
    u_report_free(&working);
    u_report_free(&locals);

    pthread_mutex_lock(&um->mu);
    um->active_threads--;
    pthread_cond_broadcast(&um->cv);
    pthread_mutex_unlock(&um->mu);
    return NULL;
}

static bool u_start_refresh_locked(UsageManager *um, bool refresh) {
    if (um->job_running) return true;
    int64_t now_s = unix_time_s();
    if (!refresh && um->cached_json && um->cached_at_sec > 0 &&
        (now_s - um->cached_at_sec) < USAGE_CACHE_TTL_SEC) {
        return false;
    }
    if (um->stopping) return false;

    time_t now = time(NULL);
    UsageReport r;
    u_init_empty_report(&r, um->host_name, now);
    if (um->has_cached_report && strcmp(um->cached_report.day, r.day) == 0) {
        u_report_copy(&r, &um->cached_report);
    }
    r.refreshing = true;
    r.provider_count = USAGE_PROVIDER_COUNT;
    r.providers[2].provider = "antigravity";
    r.providers[3].provider = "grok";
    for (size_t i = 0; i < USAGE_PROVIDER_COUNT; i++) {
        r.providers[i].quota_loading = true;
        r.providers[i].local_loading = true;
    }
    u_publish_report_locked(um, &r);
    u_report_free(&r);

    FullRefreshTask *task = (FullRefreshTask *)malloc(sizeof(*task));
    if (!task) return false;
    task->um = um;
    task->refresh = refresh;

    um->job_running = true;
    um->active_threads++;
    pthread_t tid;
    if (pthread_create(&tid, NULL, u_full_refresh_thread, task) == 0) {
        pthread_detach(tid);
        return true;
    }
    um->job_running = false;
    um->active_threads--;
    free(task);
    return false;
}

/* --- Public API --- */

UsageManager *usage_create(const char *home_dir, const char *host_name) {
    UsageManager *um = (UsageManager *)calloc(1, sizeof(*um));
    if (!um) return NULL;
    snprintf(um->home_dir, sizeof(um->home_dir), "%s", home_dir ? home_dir : "");
    snprintf(um->host_name, sizeof(um->host_name), "%s", host_name ? host_name : "");
    pthread_mutex_init(&um->mu, NULL);
    pthread_cond_init(&um->cv, NULL);
    pthread_mutex_init(&um->intern_mu, NULL);
    pthread_mutex_init(&um->scan_mu, NULL);
    pthread_cond_init(&um->scan_cv, NULL);

    /* Index 0 in model and tier pools is always empty string "" */
    um->model_pool = (char **)calloc(16, sizeof(char *));
    if (um->model_pool) {
        um->model_pool_cap = 16;
        um->model_pool[um->model_pool_len++] = u_strdup("");
    }
    um->tier_pool = (char **)calloc(8, sizeof(char *));
    if (um->tier_pool) {
        um->tier_pool_cap = 8;
        um->tier_pool[um->tier_pool_len++] = u_strdup("");
    }

    u_load_local_cache(um);
    return um;
}

void usage_destroy(UsageManager *um) {
    if (!um) return;
    pthread_mutex_lock(&um->mu);
    um->stopping = true;
    pthread_cond_broadcast(&um->cv);
    while (um->active_threads > 0) {
        pthread_cond_wait(&um->cv, &um->mu);
    }
    pthread_mutex_unlock(&um->mu);

    free(um->cached_json);
    u_report_free(&um->cached_report);
    for (size_t i = 0; i < USAGE_PROVIDER_COUNT; i++) {
        u_provider_free(&um->quotas[i].data);
    }
    for (size_t i = 0; i < um->file_count; i++) {
        u_file_cache_free(&um->files[i]);
    }
    free(um->files);
    for (size_t i = 0; i < um->model_pool_len; i++) free(um->model_pool[i]);
    free(um->model_pool);
    for (size_t i = 0; i < um->tier_pool_len; i++) free(um->tier_pool[i]);
    free(um->tier_pool);

    pthread_cond_destroy(&um->scan_cv);
    pthread_mutex_destroy(&um->scan_mu);
    pthread_mutex_destroy(&um->intern_mu);
    pthread_cond_destroy(&um->cv);
    pthread_mutex_destroy(&um->mu);
    free(um);
}

static char *u_live_json(UsageManager *um, bool force_refresh, size_t *out_len) {
    pthread_mutex_lock(&um->mu);
    (void)u_start_refresh_locked(um, force_refresh);
    char *copy = NULL;
    size_t len = 0;
    if (um->cached_json) {
        copy = u_strdup_n(um->cached_json, um->cached_len);
        len = copy ? um->cached_len : 0;
    } else {
        UsageReport empty;
        u_init_empty_report(&empty, um->host_name, time(NULL));
        copy = u_serialize_report(&empty, &len);
        u_report_free(&empty);
    }
    pthread_mutex_unlock(&um->mu);
    if (out_len) *out_len = len;
    return copy;
}

static char *u_context_quota_json(UsageManager *um, uint8_t prov, bool refresh,
                                  size_t *out_len, bool *out_timed_out) {
    *out_timed_out = false;
    pthread_mutex_lock(&um->mu);
    u_ensure_quota_locked(um, prov, refresh);

    if (um->quotas[prov].running && (!um->quotas[prov].has_data || um->quotas[prov].data.quota_at == 0)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += USAGE_WAIT_TIMEOUT_SEC;
        while (!um->stopping && um->quotas[prov].running) {
            if (pthread_cond_timedwait(&um->cv, &um->mu, &ts) == ETIMEDOUT) {
                *out_timed_out = true;
                pthread_mutex_unlock(&um->mu);
                return NULL;
            }
        }
    }

    UsageReport r;
    u_init_empty_report(&r, um->host_name, time(NULL));
    r.provider_count = 1;
    if (um->quotas[prov].has_data) {
        u_provider_copy(&r.providers[0], &um->quotas[prov].data);
    } else {
        static const char *const kNames[4] = {"codex", "claude", "antigravity", "grok"};
        r.providers[0].provider = kNames[prov < 4 ? prov : 0];
    }
    r.providers[0].quota_loading = um->quotas[prov].running;
    r.refreshing = r.providers[0].quota_loading;
    r.updated_at = r.providers[0].quota_at;
    pthread_mutex_unlock(&um->mu);

    char *json = u_serialize_report(&r, out_len);
    u_report_free(&r);
    return json;
}

void usage_append_cached_quotas_obj(UsageManager *um, yyjson_mut_doc *doc, yyjson_mut_val *obj) {
    if (!um || !doc || !obj) return;
    static const char *const kNames[USAGE_PROVIDER_COUNT] = {
        "codex", "claude", "antigravity", "grok"
    };
    pthread_mutex_lock(&um->mu);
    yyjson_mut_obj_add_bool(doc, obj, "cached", um->has_cached_report);
    yyjson_mut_obj_add_sint(doc, obj, "updatedAt", um->has_cached_report ? um->cached_report.updated_at : 0);
    yyjson_mut_val *provs = yyjson_mut_obj(doc);
    for (size_t i = 0u; i < USAGE_PROVIDER_COUNT; i++) {
        const ProviderUsage *q = um->quotas[i].has_data
            ? &um->quotas[i].data
            : (um->has_cached_report ? &um->cached_report.providers[i] : NULL);
        yyjson_mut_val *po = yyjson_mut_obj(doc);
        if (q) {
            yyjson_mut_obj_add_strcpy(doc, po, "plan", q->plan);
            yyjson_mut_obj_add_sint(doc, po, "quotaAt", q->quota_at);
            yyjson_mut_obj_add_strcpy(doc, po, "quotaError", q->quota_error);
            yyjson_mut_val *warr = yyjson_mut_arr(doc);
            for (size_t w = 0u; w < q->window_count; w++) {
                yyjson_mut_val *wo = yyjson_mut_obj(doc);
                yyjson_mut_obj_add_strcpy(doc, wo, "label", q->windows[w].label);
                yyjson_mut_obj_add_real(doc, wo, "usedPercent", q->windows[w].used);
                yyjson_mut_obj_add_real(doc, wo, "remainingPercent", q->windows[w].remaining);
                yyjson_mut_obj_add_sint(doc, wo, "resetsAt", q->windows[w].reset_at);
                yyjson_mut_arr_add_val(warr, wo);
            }
            yyjson_mut_obj_add_val(doc, po, "windows", warr);
        } else {
            yyjson_mut_obj_add_str(doc, po, "plan", "");
            yyjson_mut_obj_add_sint(doc, po, "quotaAt", 0);
            yyjson_mut_obj_add_str(doc, po, "quotaError", "");
            yyjson_mut_obj_add_val(doc, po, "windows", yyjson_mut_arr(doc));
        }
        yyjson_mut_obj_add_val(doc, provs, kNames[i], po);
    }
    yyjson_mut_obj_add_val(doc, obj, "providers", provs);
    pthread_mutex_unlock(&um->mu);
}

char *usage_collect_json(UsageManager *um, bool force_refresh, size_t *out_len) {
    if (!um) return NULL;
    pthread_mutex_lock(&um->mu);
    bool started = u_start_refresh_locked(um, force_refresh);
    if (started) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += USAGE_WAIT_TIMEOUT_SEC;
        while (!um->stopping && um->job_running) {
            if (pthread_cond_timedwait(&um->cv, &um->mu, &ts) == ETIMEDOUT) {
                pthread_mutex_unlock(&um->mu);
                if (out_len) *out_len = 0;
                return NULL;
            }
        }
    }
    char *copy = NULL;
    size_t len = 0;
    if (um->cached_json) {
        copy = u_strdup_n(um->cached_json, um->cached_len);
        len = copy ? um->cached_len : 0;
    } else {
        UsageReport empty;
        u_init_empty_report(&empty, um->host_name, time(NULL));
        copy = u_serialize_report(&empty, &len);
        u_report_free(&empty);
    }
    pthread_mutex_unlock(&um->mu);
    if (out_len) *out_len = len;
    return copy;
}

static void u_set_text_error(HttpResponse *resp, int status, const char *msg, const char *extra_hdr) {
    resp->status = status;
    snprintf(resp->content_type, sizeof(resp->content_type), "text/plain; charset=utf-8");
    if (extra_hdr) {
        snprintf(resp->extra_headers, sizeof(resp->extra_headers), "%s", extra_hdr);
    } else {
        resp->extra_headers[0] = '\0';
    }
    size_t n = strlen(msg);
    resp->body = (uint8_t *)u_strdup_n(msg, n);
    resp->body_len = resp->body ? n : 0;
    resp->owns_body = true;
}

void usage_handle_http(UsageManager *um, const HttpRequest *req, HttpResponse *resp) {
    if (!um || !req || !resp) return;
    if (strcmp(req->method, "GET") != 0) {
        u_set_text_error(resp, 405, "Use GET\n", "Allow: GET\r\n");
        return;
    }

    char provider[64] = {0};
    char refresh_s[16] = {0};
    char live_s[16] = {0};
    (void)query_get(req->query, "provider", provider, sizeof(provider));
    (void)query_get(req->query, "refresh", refresh_s, sizeof(refresh_s));
    (void)query_get(req->query, "live", live_s, sizeof(live_s));

    bool refresh = (strcmp(refresh_s, "1") == 0);
    bool live = (strcmp(live_s, "1") == 0);

    if (provider[0] != '\0' &&
        strcmp(provider, "codex") != 0 &&
        strcmp(provider, "claude") != 0 &&
        strcmp(provider, "antigravity") != 0 &&
        strcmp(provider, "grok") != 0) {
        u_set_text_error(resp, 400, "Unknown Provider\n", NULL);
        return;
    }

    char *json = NULL;
    size_t json_len = 0;
    if (provider[0] != '\0') {
        uint8_t prov = (strcmp(provider, "grok") == 0) ? 3 :
                       ((strcmp(provider, "antigravity") == 0) ? 2 :
                       ((strcmp(provider, "claude") == 0) ? 1 : 0));
        bool timed_out = false;
        json = u_context_quota_json(um, prov, refresh, &json_len, &timed_out);
        if (timed_out) {
            u_set_text_error(resp, 504, "Usage Refresh Timed Out\n", NULL);
            return;
        }
    } else if (live) {
        json = u_live_json(um, refresh, &json_len);
    } else {
        json = usage_collect_json(um, refresh, &json_len);
        if (!json) {
            u_set_text_error(resp, 504, "Usage Refresh Timed Out\n", NULL);
            return;
        }
    }

    if (!json) {
        u_set_text_error(resp, 500, "Out Of Memory\n", NULL);
        return;
    }
    resp->status = 200;
    snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
    snprintf(resp->extra_headers, sizeof(resp->extra_headers), "Cache-Control: no-store\r\n");
    resp->body = (uint8_t *)json;
    resp->body_len = json_len;
    resp->owns_body = true;
}
