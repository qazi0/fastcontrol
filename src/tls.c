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

#ifndef _WIN32
#include <arpa/inet.h>
#endif
#include <errno.h>
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#ifndef _WIN32
#include <pthread.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define TLS_MAX_SANS 48u
#define TLS_SAN_STR_CAP 256u
#define TLS_CHECK_INTERVAL_MS (24ULL * 3600ULL * 1000ULL)

struct TlsContext {
    pthread_mutex_t mu;
    SSL_CTX *ssl_ctx;
    char tls_dir[512];
    char pin_hex[65];
    char last_sans[TLS_MAX_SANS][TLS_SAN_STR_CAP];
    size_t last_san_count;
    uint64_t next_check_ms;
};

static bool tls_is_sep(char c) {
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

static bool mkdir_recursive(const char *path, mode_t mode) {
    if (!path || path[0] == '\0') {
        return false;
    }
    char tmp[1024];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) {
        return false;
    }
    memcpy(tmp, path, len + 1);
    while (len > 1 && tls_is_sep(tmp[len - 1])) {
#ifdef _WIN32
        if (len == 3 && tmp[1] == ':') {
            break;
        }
#endif
        tmp[--len] = '\0';
    }
    char *start = tmp + 1;
#ifdef _WIN32
    if (len >= 2 && tmp[1] == ':') {
        if (len == 2 || (len == 3 && tls_is_sep(tmp[2]))) {
            return true;
        }
        start = tmp + 3;
    }
#endif
    for (char *p = start; *p != '\0'; p++) {
        if (tls_is_sep(*p)) {
            char saved = *p;
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return false;
            }
            *p = saved;
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

static bool is_ip_literal(const char *name) {
    if (!name || name[0] == '\0') {
        return false;
    }
    struct in_addr v4;
    if (inet_pton(AF_INET, name, &v4) == 1) {
        return true;
    }
    struct in6_addr v6;
    if (inet_pton(AF_INET6, name, &v6) == 1) {
        return true;
    }
    return false;
}

static bool compute_spki_pin_hex(const X509 *cert, char out_pin[65]) {
    if (!cert || !out_pin) {
        return false;
    }
    X509_PUBKEY *pubkey = X509_get_X509_PUBKEY(cert);
    if (!pubkey) {
        return false;
    }
    unsigned char *der = NULL;
    int der_len = i2d_X509_PUBKEY(pubkey, &der);
    if (der_len <= 0 || !der) {
        return false;
    }
    unsigned char digest[32];
    unsigned int digest_len = 0;
    int ok = EVP_Digest(der, (size_t)der_len, digest, &digest_len, EVP_sha256(), NULL);
    OPENSSL_free(der);
    if (ok != 1 || digest_len != 32) {
        return false;
    }
    static const char hex_chars[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        out_pin[i * 2] = hex_chars[(digest[i] >> 4) & 0x0Fu];
        out_pin[i * 2 + 1] = hex_chars[digest[i] & 0x0Fu];
    }
    out_pin[64] = '\0';
    return true;
}

bool tls_x509_spki_pin_hex(const void *x509_cert, char out_pin[65]) {
    return compute_spki_pin_hex((const X509 *)x509_cert, out_pin);
}

static bool cert_matches_policy(X509 *cert, EVP_PKEY *pkey, const char *const *san_ips, size_t san_count) {
    if (!cert || !pkey) {
        return false;
    }
    if (X509_check_private_key(cert, pkey) != 1) {
        return false;
    }
    time_t now_t = time(NULL);
    time_t renew_threshold = now_t + (time_t)(30 * 24 * 3600);
    if (X509_cmp_time(X509_get0_notBefore(cert), &now_t) > 0) {
        return false;
    }
    if (X509_cmp_time(X509_get0_notAfter(cert), &renew_threshold) <= 0) {
        return false;
    }
    for (size_t i = 0; i < san_count; i++) {
        const char *name = san_ips[i];
        if (!name || name[0] == '\0') {
            continue;
        }
        if (is_ip_literal(name)) {
            if (X509_check_ip_asc(cert, name, 0) != 1) {
                return false;
            }
        } else {
            if (X509_check_host(cert, name, strlen(name), 0, NULL) != 1) {
                return false;
            }
        }
    }
    return true;
}

static bool add_x509_ext(X509 *cert, int nid, const char *value) {
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, cert, cert, NULL, NULL, 0);
    X509_EXTENSION *ext = X509V3_EXT_conf_nid(NULL, &ctx, nid, value);
    if (!ext) {
        return false;
    }
    int ok = X509_add_ext(cert, ext, -1);
    X509_EXTENSION_free(ext);
    return ok == 1;
}

static X509 *generate_relay_cert(EVP_PKEY *pkey, const char *const *san_ips, size_t san_count) {
    X509 *cert = X509_new();
    if (!cert) {
        return NULL;
    }
    if (X509_set_version(cert, 2) != 1) {
        X509_free(cert);
        return NULL;
    }

    /* Random positive 128-bit serial number matching relay_tls.go */
    unsigned char serial_bytes[16];
    if (RAND_bytes(serial_bytes, (int)sizeof(serial_bytes)) != 1) {
        X509_free(cert);
        return NULL;
    }
    serial_bytes[0] &= 0x7Fu;
    bool all_zero = true;
    for (size_t i = 0; i < sizeof(serial_bytes); i++) {
        if (serial_bytes[i] != 0) {
            all_zero = false;
            break;
        }
    }
    if (all_zero) {
        serial_bytes[15] = 1;
    }
    BIGNUM *bn = BN_bin2bn(serial_bytes, (int)sizeof(serial_bytes), NULL);
    ASN1_INTEGER *serial = bn ? BN_to_ASN1_INTEGER(bn, NULL) : NULL;
    BN_free(bn);
    if (!serial || X509_set_serialNumber(cert, serial) != 1) {
        ASN1_INTEGER_free(serial);
        X509_free(cert);
        return NULL;
    }
    ASN1_INTEGER_free(serial);

    if (!X509_time_adj_ex(X509_getm_notBefore(cert), 0, -3600L, NULL) ||
        !X509_time_adj_ex(X509_getm_notAfter(cert), 365, 0L, NULL)) {
        X509_free(cert);
        return NULL;
    }

    X509_NAME *subj = X509_get_subject_name(cert);
    if (!subj ||
        X509_NAME_add_entry_by_txt(subj, "CN", MBSTRING_ASC, (const unsigned char *)"fastcontrol", -1, -1, 0) != 1 ||
        X509_set_issuer_name(cert, subj) != 1) {
        X509_free(cert);
        return NULL;
    }

    if (X509_set_pubkey(cert, pkey) != 1) {
        X509_free(cert);
        return NULL;
    }

    if (!add_x509_ext(cert, NID_basic_constraints, "critical,CA:FALSE") ||
        !add_x509_ext(cert, NID_key_usage, "critical,digitalSignature") ||
        !add_x509_ext(cert, NID_ext_key_usage, "serverAuth")) {
        X509_free(cert);
        return NULL;
    }

    /* Build deduplicated SubjectAltName list */
    StrBuf san_buf;
    strbuf_init(&san_buf);
    for (size_t i = 0; i < san_count; i++) {
        const char *name = san_ips[i];
        if (!name || name[0] == '\0') {
            continue;
        }
        bool dup = false;
        for (size_t j = 0; j < i; j++) {
            if (san_ips[j] && strcmp(san_ips[j], name) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        if (san_buf.len > 0) {
            if (!strbuf_append_str(&san_buf, ",")) {
                strbuf_free(&san_buf);
                X509_free(cert);
                return NULL;
            }
        }
        const char *prefix = is_ip_literal(name) ? "IP:" : "DNS:";
        if (!strbuf_append_str(&san_buf, prefix) || !strbuf_append_str(&san_buf, name)) {
            strbuf_free(&san_buf);
            X509_free(cert);
            return NULL;
        }
    }
    if (san_buf.len > 0) {
        bool ok = add_x509_ext(cert, NID_subject_alt_name, san_buf.data);
        strbuf_free(&san_buf);
        if (!ok) {
            X509_free(cert);
            return NULL;
        }
    } else {
        strbuf_free(&san_buf);
    }

    if (X509_sign(cert, pkey, EVP_sha256()) <= 0) {
        X509_free(cert);
        return NULL;
    }
    return cert;
}

static bool write_pkey_pkcs8_pem(const char *path, EVP_PKEY *pkey) {
    BIO *bio = BIO_new(BIO_s_mem());
    if (!bio) {
        return false;
    }
    if (PEM_write_bio_PKCS8PrivateKey(bio, pkey, NULL, NULL, 0, NULL, NULL) != 1) {
        BIO_free(bio);
        return false;
    }
    char *data = NULL;
    long len = BIO_get_mem_data(bio, &data);
    bool ok = false;
    if (len > 0 && data) {
        ok = write_file_atomic(path, data, (size_t)len, 0600u);
    }
    BIO_free(bio);
    return ok;
}

static bool write_cert_pem(const char *path, X509 *cert) {
    BIO *bio = BIO_new(BIO_s_mem());
    if (!bio) {
        return false;
    }
    if (PEM_write_bio_X509(bio, cert) != 1) {
        BIO_free(bio);
        return false;
    }
    char *data = NULL;
    long len = BIO_get_mem_data(bio, &data);
    bool ok = false;
    if (len > 0 && data) {
        ok = write_file_atomic(path, data, (size_t)len, 0600u);
    }
    BIO_free(bio);
    return ok;
}

static int cmp_san_str(const void *a, const void *b) {
    return strcmp((const char *)a, (const char *)b);
}

static size_t normalize_san_list(
    const char *const *in_sans,
    size_t in_count,
    char out_sans[TLS_MAX_SANS][TLS_SAN_STR_CAP]
) {
    size_t count = 0;
    for (size_t i = 0; i < in_count && count < TLS_MAX_SANS; i++) {
        const char *s = in_sans[i];
        if (!s || s[0] == '\0') {
            continue;
        }
        bool dup = false;
        for (size_t j = 0; j < count; j++) {
            if (strcmp(out_sans[j], s) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            snprintf(out_sans[count], TLS_SAN_STR_CAP, "%s", s);
            count++;
        }
    }
    if (count > 1) {
        qsort(out_sans, count, TLS_SAN_STR_CAP, cmp_san_str);
    }
    return count;
}

static bool san_lists_equal(
    char a[TLS_MAX_SANS][TLS_SAN_STR_CAP],
    size_t acount,
    char b[TLS_MAX_SANS][TLS_SAN_STR_CAP],
    size_t bcount
) {
    if (acount != bcount) {
        return false;
    }
    for (size_t i = 0; i < acount; i++) {
        if (strcmp(a[i], b[i]) != 0) {
            return false;
        }
    }
    return true;
}

static RelayStatus load_or_build_ssl_ctx(
    const char *tls_dir,
    const char *const *san_ips,
    size_t san_count,
    bool allow_create_key,
    SSL_CTX **out_ssl_ctx,
    char out_pin_hex[65],
    bool *out_regenerated
) {
    *out_ssl_ctx = NULL;
    if (out_regenerated) {
        *out_regenerated = false;
    }

    char key_path[768];
    char cert_path[768];
    int kn = snprintf(key_path, sizeof(key_path), "%s/key.pem", tls_dir);
    int cn = snprintf(cert_path, sizeof(cert_path), "%s/cert.pem", tls_dir);
    if (kn <= 0 || (size_t)kn >= sizeof(key_path) || cn <= 0 || (size_t)cn >= sizeof(cert_path)) {
        return STATUS_ERR_INVALID;
    }

    EVP_PKEY *pkey = NULL;
    FILE *kfp = fopen(key_path, "rb");
    if (kfp) {
        pkey = PEM_read_PrivateKey(kfp, NULL, NULL, NULL);
        fclose(kfp);
        if (!pkey || !EVP_PKEY_is_a(pkey, "EC")) {
            EVP_PKEY_free(pkey);
            return STATUS_ERR_TLS;
        }
    } else if (errno != ENOENT) {
        return STATUS_ERR_IO;
    } else {
        if (!allow_create_key) {
            return STATUS_ERR_TLS;
        }
        /* Never silently replace a lost key while its certificate still exists. */
        struct stat cst;
        if (stat(cert_path, &cst) == 0) {
            return STATUS_ERR_TLS;
        }
        pkey = EVP_PKEY_Q_keygen(NULL, NULL, "EC", "P-256");
        if (!pkey) {
            return STATUS_ERR_TLS;
        }
        if (!write_pkey_pkcs8_pem(key_path, pkey)) {
            EVP_PKEY_free(pkey);
            return STATUS_ERR_IO;
        }
    }

    X509 *cert = NULL;
    FILE *cfp = fopen(cert_path, "rb");
    if (cfp) {
        X509 *loaded = PEM_read_X509(cfp, NULL, NULL, NULL);
        fclose(cfp);
        if (loaded && cert_matches_policy(loaded, pkey, san_ips, san_count)) {
            cert = loaded;
        } else {
            X509_free(loaded);
        }
    } else if (errno != ENOENT) {
        EVP_PKEY_free(pkey);
        return STATUS_ERR_IO;
    }

    if (!cert) {
        cert = generate_relay_cert(pkey, san_ips, san_count);
        if (!cert) {
            EVP_PKEY_free(pkey);
            return STATUS_ERR_TLS;
        }
        if (!write_cert_pem(cert_path, cert)) {
            X509_free(cert);
            EVP_PKEY_free(pkey);
            return STATUS_ERR_IO;
        }
        if (out_regenerated) {
            *out_regenerated = true;
        }
    }

    char pin[65];
    if (!compute_spki_pin_hex(cert, pin)) {
        X509_free(cert);
        EVP_PKEY_free(pkey);
        return STATUS_ERR_TLS;
    }

    SSL_CTX *ssl_ctx = SSL_CTX_new(TLS_server_method());
    if (!ssl_ctx) {
        X509_free(cert);
        EVP_PKEY_free(pkey);
        return STATUS_ERR_TLS;
    }

    SSL_CTX_set_min_proto_version(ssl_ctx, TLS1_2_VERSION);
    SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_mode(ssl_ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

    if (SSL_CTX_use_certificate(ssl_ctx, cert) != 1 ||
        SSL_CTX_use_PrivateKey(ssl_ctx, pkey) != 1 ||
        SSL_CTX_check_private_key(ssl_ctx) != 1) {
        SSL_CTX_free(ssl_ctx);
        X509_free(cert);
        EVP_PKEY_free(pkey);
        return STATUS_ERR_TLS;
    }

    X509_free(cert);
    EVP_PKEY_free(pkey);

    if (out_pin_hex) {
        memcpy(out_pin_hex, pin, 65);
    }
    *out_ssl_ctx = ssl_ctx;
    return STATUS_OK;
}

RelayStatus tls_create(const char *tls_dir, const char *const *san_ips, size_t san_count, TlsContext **out_ctx, char out_pin_hex[65]) {
    if (!tls_dir || tls_dir[0] == '\0' || !out_ctx) {
        return STATUS_ERR_INVALID;
    }
    *out_ctx = NULL;
    if (out_pin_hex) {
        out_pin_hex[0] = '\0';
    }

    if (!mkdir_recursive(tls_dir, 0700)) {
        return STATUS_ERR_IO;
    }

    char norm_sans[TLS_MAX_SANS][TLS_SAN_STR_CAP];
    size_t norm_count = normalize_san_list(san_ips, san_count, norm_sans);
    const char *san_ptrs[TLS_MAX_SANS];
    for (size_t i = 0; i < norm_count; i++) {
        san_ptrs[i] = norm_sans[i];
    }

    SSL_CTX *ssl_ctx = NULL;
    char pin[65];
    RelayStatus st = load_or_build_ssl_ctx(tls_dir, san_ptrs, norm_count, true, &ssl_ctx, pin, NULL);
    if (st != STATUS_OK) {
        return st;
    }

    TlsContext *ctx = (TlsContext *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        SSL_CTX_free(ssl_ctx);
        return STATUS_ERR_NOMEM;
    }
    pthread_mutex_init(&ctx->mu, NULL);
    ctx->ssl_ctx = ssl_ctx;
    snprintf(ctx->tls_dir, sizeof(ctx->tls_dir), "%s", tls_dir);
    memcpy(ctx->pin_hex, pin, sizeof(ctx->pin_hex));
    ctx->last_san_count = norm_count;
    for (size_t i = 0; i < norm_count; i++) {
        memcpy(ctx->last_sans[i], norm_sans[i], TLS_SAN_STR_CAP);
    }
    ctx->next_check_ms = monotonic_ms() + TLS_CHECK_INTERVAL_MS;

    if (out_pin_hex) {
        memcpy(out_pin_hex, pin, 65);
    }
    *out_ctx = ctx;
    return STATUS_OK;
}

RelayStatus tls_refresh_sans(TlsContext *ctx, const char *const *san_ips, size_t san_count) {
    if (!ctx) {
        return STATUS_ERR_INVALID;
    }

    char norm_sans[TLS_MAX_SANS][TLS_SAN_STR_CAP];
    size_t norm_count = normalize_san_list(san_ips, san_count, norm_sans);
    uint64_t now_ms = monotonic_ms();

    pthread_mutex_lock(&ctx->mu);
    bool same = san_lists_equal(ctx->last_sans, ctx->last_san_count, norm_sans, norm_count);
    if (same && now_ms < ctx->next_check_ms) {
        pthread_mutex_unlock(&ctx->mu);
        return STATUS_OK;
    }

    const char *san_ptrs[TLS_MAX_SANS];
    for (size_t i = 0; i < norm_count; i++) {
        san_ptrs[i] = norm_sans[i];
    }

    SSL_CTX *new_ctx = NULL;
    char new_pin[65];
    bool regenerated = false;
    RelayStatus st = load_or_build_ssl_ctx(ctx->tls_dir, san_ptrs, norm_count, false, &new_ctx, new_pin, &regenerated);
    if (st != STATUS_OK || !new_ctx) {
        pthread_mutex_unlock(&ctx->mu);
        return st != STATUS_OK ? st : STATUS_ERR_TLS;
    }

    if (strcmp(new_pin, ctx->pin_hex) != 0) {
        SSL_CTX_free(new_ctx);
        pthread_mutex_unlock(&ctx->mu);
        return STATUS_ERR_TLS;
    }

    SSL_CTX *old_ctx = NULL;
    if (regenerated) {
        old_ctx = ctx->ssl_ctx;
        ctx->ssl_ctx = new_ctx;
    } else {
        /* Cert on disk already matched policy; discard redundant SSL_CTX */
        old_ctx = new_ctx;
    }

    ctx->last_san_count = norm_count;
    for (size_t i = 0; i < norm_count; i++) {
        memcpy(ctx->last_sans[i], norm_sans[i], TLS_SAN_STR_CAP);
    }
    ctx->next_check_ms = now_ms + TLS_CHECK_INTERVAL_MS;
    pthread_mutex_unlock(&ctx->mu);

    if (old_ctx) {
        SSL_CTX_free(old_ctx);
    }
    return STATUS_OK;
}

void *tls_acquire_ssl_ctx(TlsContext *ctx) {
    if (!ctx) {
        return NULL;
    }
    pthread_mutex_lock(&ctx->mu);
    SSL_CTX *sctx = ctx->ssl_ctx;
    if (sctx && SSL_CTX_up_ref(sctx) != 1) {
        sctx = NULL;
    }
    pthread_mutex_unlock(&ctx->mu);
    return (void *)sctx;
}

void tls_destroy(TlsContext *ctx) {
    if (!ctx) {
        return;
    }
    pthread_mutex_lock(&ctx->mu);
    SSL_CTX *sctx = ctx->ssl_ctx;
    ctx->ssl_ctx = NULL;
    pthread_mutex_unlock(&ctx->mu);
    if (sctx) {
        SSL_CTX_free(sctx);
    }
    pthread_mutex_destroy(&ctx->mu);
    free(ctx);
}

void *tls_ssl_ctx(TlsContext *ctx) {
    if (!ctx) {
        return NULL;
    }
    pthread_mutex_lock(&ctx->mu);
    SSL_CTX *sctx = ctx->ssl_ctx;
    pthread_mutex_unlock(&ctx->mu);
    return (void *)sctx;
}
