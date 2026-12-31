/*
 * High-density C17 invariant, security, concurrency, and JSONL microbenchmark
 * suite for fastcontrol.
 *
 * Strictly -std=c17 -Wall -Wextra -Wpedantic -Wshadow -Werror, zero leaks.
 */

#include "types.h"
#include "screen/fc_gui.h"
#include "screen/md_input.h"
#include "../src/screen/core/md_internal.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

static const char *test_tmp_root(void) {
#ifdef _WIN32
    const char *t = getenv("TEMP");
    if (!t || !t[0]) t = getenv("TMP");
    return (t && t[0]) ? t : ".";
#else
    return "/tmp";
#endif
}

static char *test_make_tmpdir(const char *prefix, char out_buf[256]) {
    snprintf(out_buf, 256, "%s/%s_XXXXXX", test_tmp_root(), prefix);
    return mkdtemp(out_buf);
}

extern bool ws_negotiate_deflate(const char *sec_ws_extensions, char *out_header, size_t out_cap);
extern bool ws_deflate_compress(const uint8_t *in, size_t in_len, uint8_t **out, size_t *out_len);
extern int ws_deflate_decompress(
    const uint8_t *in,
    size_t in_len,
    size_t max_out_bytes,
    uint8_t **out,
    size_t *out_len
);
extern void ws_serve_connection_ex(
    Hub *hub,
    int fd,
    void *ssl_handle,
    const char *sec_ws_key,
    const char *sec_ws_extensions,
    bool events_only,
    const uint8_t *prefetched,
    size_t prefetched_len,
    const atomic_int *server_stop_flag
);
extern void hub_set_activity_grace_ms(Hub *hub, uint64_t grace_ms);
extern void fc_gui_engine_set_snapshot_ttl_ms(FcGuiEngine *eng, uint64_t ttl_ms);
extern bool fc_gui_engine_store_test_snapshot(FcGuiEngine *eng,
                                              const FcGuiTransform *tr,
                                              const FcGuiAxTree *ax,
                                              const FcGuiRawFrame *frame,
                                              char out_id[FC_GUI_SNAP_ID_CAP]);
extern FcGuiStatus fc_gui_engine_lookup_test_snapshot(FcGuiEngine *eng,
                                                      const char *snap_id,
                                                      FcGuiTransform *out_tr);
extern bool fc_gui_etag_matches(const char *if_none_match, const char *exact_hash_hex);
extern void fc_gui_test_normalize_ax_tree(FcGuiAxTree *tree);
extern bool fc_gui_test_is_modal_targeted(const FcGuiModalList *modals,
                                          uint32_t target_wid,
                                          bool has_pt,
                                          double hx,
                                          double hy);
extern bool fc_gui_test_is_blocked_ocr_app(const char *app_name, const char *bundle_or_exe);
extern bool fc_gui_test_match_ax_text(const FcGuiAxTree *tree,
                                      const char *query,
                                      FcGuiRect *out_bounds,
                                      uint32_t *out_idx);
extern bool fc_gui_test_match_ocr_text(const FcGuiOcrResult *ocr,
                                       const char *query,
                                       FcGuiRect *out_bounds,
                                       uint32_t *out_idx);
extern void fc_gui_test_filter_ocr_query(FcGuiOcrResult *ocr, const char *query);
extern bool fc_gui_test_should_run_ocr_fallback(const FcGuiAxTree *opt_tree,
                                                bool include_ocr,
                                                bool ocr_fallback);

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

#define RUN_TEST(fn)                                 \
    do {                                             \
        int before = g_fail;                         \
        fn();                                        \
        if (g_fail == before) {                      \
            g_pass++;                                \
            printf("[PASS] %s\n", #fn);              \
        } else {                                     \
            printf("[FAIL] %s\n", #fn);              \
        }                                            \
    } while (0)

static bool write_text_file(const char *path, const char *content) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    size_t n = strlen(content);
    bool ok = (n == 0) || (fwrite(content, 1, n, f) == n);
    if (fclose(f) != 0) ok = false;
    return ok;
}

static bool compute_cert_spki_sha256_hex(const char *cert_path, char out_hex[65]) {
    FILE *f = fopen(cert_path, "rb");
    if (!f) return false;
    X509 *cert = PEM_read_X509(f, NULL, NULL, NULL);
    fclose(f);
    if (!cert) return false;

    X509_PUBKEY *pubkey = X509_get_X509_PUBKEY(cert);
    unsigned char *der = NULL;
    int der_len = i2d_X509_PUBKEY(pubkey, &der);
    if (der_len <= 0 || !der) {
        X509_free(cert);
        return false;
    }

    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(der, (size_t)der_len, digest);
    OPENSSL_free(der);
    X509_free(cert);

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < SHA256_DIGEST_LENGTH; i++) {
        out_hex[i * 2] = hex[(digest[i] >> 4) & 0x0F];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    out_hex[64] = '\0';
    return true;
}

/* 1. Utility, StrBuf, URL encoding, query parsing, UUID, atomic files, UTF-8, yyjson */
static void test_util_and_yyjson(void) {
    uint64_t m0 = monotonic_ms();
    int64_t ms_unix = unix_time_ms();
    int64_t u0 = unix_time_s();
    uint64_t m1 = monotonic_ms();
    CHECK(m1 >= m0, "monotonic_ms must be monotonic");
    CHECK(ms_unix > 1700000000000LL, "unix_time_ms out of range");
    CHECK(u0 > 1700000000LL, "unix_time_s out of range");

    /* UTF-8 sanitizer (Opus P2 #18) */
    size_t slen = 0;
    const char valid_utf8[] = "Hello \xE2\x9C\x93 \xF0\x9F\x9A\x80";
    char *s_ok = utf8_sanitize(valid_utf8, sizeof(valid_utf8) - 1, &slen);
    CHECK(s_ok != NULL && slen == sizeof(valid_utf8) - 1 && memcmp(s_ok, valid_utf8, slen) == 0,
          "utf8_sanitize altered valid UTF-8");
    free(s_ok);

    const char bad_utf8[] = {'A', (char)0xFF, 'B', (char)0xC0, (char)0xAF, 'C', (char)0xED, (char)0xA0, (char)0x80, 'D'};
    char *s_fixed = utf8_sanitize(bad_utf8, sizeof(bad_utf8), &slen);
    CHECK(s_fixed != NULL && slen > 4, "utf8_sanitize failed on invalid bytes");
    CHECK(s_fixed[0] == 'A' && s_fixed[slen - 1] == 'D', "utf8_sanitize lost ASCII boundaries");
    CHECK(strstr(s_fixed, "\xEF\xBF\xBD") != NULL, "utf8_sanitize did not insert U+FFFD");
    free(s_fixed);

    StrBuf b;
    strbuf_init(&b);
    CHECK(b.len == 0, "fresh StrBuf len must be 0");
    CHECK(strbuf_append_str(&b, "hello "), "append_str failed");
    CHECK(strbuf_append(&b, "world", 5), "append failed");
    CHECK(b.len == 11 && memcmp(b.data, "hello world", 11) == 0, "StrBuf content mismatch");
    CHECK(strbuf_reserve(&b, 131072), "large reserve failed");
    for (int i = 0; i < 1000; i++) {
        CHECK(strbuf_append(&b, "0123456789", 10), "repeated append failed");
    }
    CHECK(b.len == 10011, "StrBuf large len mismatch");
    strbuf_free(&b);

    /* Query string extraction */
    char out[256];
    CHECK(query_get("t=abc123&events=1&path=%2Ftmp%2Fa%20b.txt", "t", out, sizeof(out)), "query_get t failed");
    CHECK(strcmp(out, "abc123") == 0, "query_get t mismatch");
    CHECK(query_get("t=abc123&events=1&path=%2Ftmp%2Fa%20b.txt", "events", out, sizeof(out)), "query_get events failed");
    CHECK(strcmp(out, "1") == 0, "query_get events mismatch");
    CHECK(query_get("t=abc123&events=1&path=%2Ftmp%2Fa%20b.txt", "path", out, sizeof(out)), "query_get path failed");
    CHECK(strcmp(out, "/tmp/a b.txt") == 0, "query_get decoded path mismatch");
    CHECK(!query_get("t=abc123&events=1", "missing", out, sizeof(out)), "missing query key should return false");

    /* URL encode/decode round-trip */
    const char *orig = "http://192.168.1.101:8788/my file?a=1&b=2#x";
    char enc[256];
    char dec[256];
    CHECK(url_encode(orig, enc, sizeof(enc)), "url_encode failed");
    CHECK(strchr(enc, ' ') == NULL && strchr(enc, '&') == NULL, "url_encode left raw metachars");
    CHECK(url_decode(enc, strlen(enc), dec, sizeof(dec)), "url_decode failed");
    CHECK(strcmp(dec, orig) == 0, "url_encode/decode roundtrip mismatch");

    /* UUID v4 format & uniqueness */
    char u1[37], u2[37];
    random_uuid(u1);
    random_uuid(u2);
    CHECK(strlen(u1) == 36 && strlen(u2) == 36, "UUID length must be 36");
    CHECK(u1[8] == '-' && u1[13] == '-' && u1[18] == '-' && u1[23] == '-', "UUID hyphen layout bad");
    CHECK(u1[14] == '4', "UUID version nibble must be 4");
    CHECK(strcmp(u1, u2) != 0, "two random UUIDs collided");

    /* Atomic write + bounded read */
    char dir_tmpl[256];
    char *dir = test_make_tmpdir("relay_test_util", dir_tmpl);
    CHECK(dir != NULL, "mkdtemp failed");
    char fpath[512];
    snprintf(fpath, sizeof(fpath), "%s/sample.bin", dir);
    const char payload[] = "atomic-payload-0123456789";
    CHECK(write_file_atomic(fpath, payload, sizeof(payload) - 1, 0600), "write_file_atomic failed");

    uint8_t *rdata = NULL;
    size_t rlen = 0;
    CHECK(read_file_bounded(fpath, 1024, &rdata, &rlen), "read_file_bounded failed");
    CHECK(rlen == sizeof(payload) - 1 && memcmp(rdata, payload, rlen) == 0, "read back mismatch");
    free(rdata);
    rdata = NULL;

    /* Bounded read must reject files larger than max_bytes */
    CHECK(!read_file_bounded(fpath, 5, &rdata, &rlen), "bounded read allowed file > max_bytes");
    free(rdata);

    unlink(fpath);
    rmdir(dir);

    /* yyjson helper round-trip */
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    CHECK(mdoc != NULL, "yyjson_mut_doc_new failed");
    yyjson_mut_val *mroot = yyjson_mut_obj(mdoc);
    yyjson_mut_doc_set_root(mdoc, mroot);
    yyjson_mut_obj_add_str(mdoc, mroot, "t", "hello");
    yyjson_mut_obj_add_int(mdoc, mroot, "v", 3);
    yyjson_mut_obj_add_bool(mdoc, mroot, "heartbeat", true);

    size_t jlen = 0;
    char *jstr = yyjson_mut_to_str(mdoc, &jlen);
    yyjson_mut_doc_free(mdoc);
    CHECK(jstr != NULL && jlen > 0, "yyjson_mut_to_str failed");

    yyjson_doc *rdoc = yyjson_read(jstr, jlen, 0);
    free(jstr);
    CHECK(rdoc != NULL, "yyjson_read failed on serialized output");
    yyjson_val *rroot = yyjson_doc_get_root(rdoc);
    CHECK(strcmp(yyjson_get_str(yyjson_obj_get(rroot, "t")), "hello") == 0, "yyjson t mismatch");
    CHECK(yyjson_get_int(yyjson_obj_get(rroot, "v")) == 3, "yyjson v mismatch");
    CHECK(yyjson_get_bool(yyjson_obj_get(rroot, "heartbeat")) == true, "yyjson heartbeat mismatch");
    yyjson_doc_free(rdoc);
}

/* 2. Constant-time auth comparison */
static void test_constant_time_auth(void) {
    const char *tok = "0123456789abcdef0123456789abcdef0123456789abcdef";
    size_t n = strlen(tok);
    CHECK(constant_time_eq(tok, n, tok, n), "identical tokens must match");
    CHECK(constant_time_eq("", 0, "", 0), "empty slices must match");
    CHECK(!constant_time_eq(tok, n, tok, n - 1), "prefix must fail");
    CHECK(!constant_time_eq(tok, n - 1, tok, n), "shorter token must fail");
    CHECK(!constant_time_eq(tok, n, "", 0), "empty vs non-empty must fail");

    char mutated[64];
    memcpy(mutated, tok, n + 1);
    mutated[0] ^= 0x01;
    CHECK(!constant_time_eq(tok, n, mutated, n), "first-byte bit flip must fail");

    memcpy(mutated, tok, n + 1);
    mutated[n / 2] ^= 0x80;
    CHECK(!constant_time_eq(tok, n, mutated, n), "middle-byte bit flip must fail");

    memcpy(mutated, tok, n + 1);
    mutated[n - 1] ^= 0x01;
    CHECK(!constant_time_eq(tok, n, mutated, n), "last-byte bit flip must fail");
}

/* 3. RFC 6455 WebSocket accept key & payload masking */
static void test_websocket_helpers(void) {
    char accept[32];
    /* RFC 6455 Section 1.3 canonical test vector */
    CHECK(ws_compute_accept_key("dGhlIHNhbXBsZSBub25jZQ==", accept), "RFC 6455 vector failed");
    CHECK(strcmp(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == 0, "RFC 6455 Sec-WebSocket-Accept mismatch");

    /* Invalid / empty keys */
    CHECK(!ws_compute_accept_key(NULL, accept), "NULL key must fail");
    CHECK(!ws_compute_accept_key("", accept), "empty key must fail");

    /* Masking / unmasking involution across edge lengths */
    const size_t lens[] = {0, 1, 2, 3, 4, 5, 7, 15, 16, 31, 64, 4097};
    const uint8_t mask[4] = {0x37, 0xfa, 0x21, 0x3d};
    for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
        size_t len = lens[i];
        uint8_t *orig = len ? (uint8_t *)malloc(len) : NULL;
        uint8_t *work = len ? (uint8_t *)malloc(len) : NULL;
        for (size_t j = 0; j < len; j++) {
            orig[j] = (uint8_t)((j * 131u + 17u) & 0xFFu);
            work[j] = orig[j];
        }
        ws_unmask_payload(work, len, mask);
        for (size_t j = 0; j < len; j++) {
            CHECK(work[j] == (uint8_t)(orig[j] ^ mask[j & 3u]), "mask byte mismatch");
        }
        ws_unmask_payload(work, len, mask);
        if (len > 0) {
            CHECK(memcmp(work, orig, len) == 0, "double unmask did not restore original");
        }
        free(orig);
        free(work);
    }
}

/* 4. Immer JSON patch engine */
static void test_immer_patches(void) {
    const char *init_json =
        "{\"title\":\"Initial\",\"status\":\"idle\",\"turns\":[{\"id\":\"t1\",\"items\":[{\"k\":\"user\",\"text\":\"hi\"}]}]}";
    yyjson_doc *idoc = yyjson_read(init_json, strlen(init_json), 0);
    CHECK(idoc != NULL, "parse init_json failed");
    yyjson_mut_doc *mdoc = yyjson_doc_mut_copy(idoc, NULL);
    yyjson_doc_free(idoc);
    CHECK(mdoc != NULL, "mut copy failed");
    yyjson_mut_val *root = yyjson_mut_doc_get_root(mdoc);

    const char *patches_json =
        "["
        "  {\"op\":\"replace\",\"path\":[\"title\"],\"value\":\"Updated\"},"
        "  {\"op\":\"add\",\"path\":[\"meta\"],\"value\":{\"live\":true}},"
        "  {\"op\":\"remove\",\"path\":[\"status\"]},"
        "  {\"op\":\"add\",\"path\":[\"turns\",0,\"items\",\"-\"],\"value\":{\"k\":\"assistant\",\"text\":\"hello\"}},"
        "  {\"op\":\"add\",\"path\":[\"turns\",\"0\",\"items\",1],\"value\":{\"k\":\"reasoning\",\"text\":\"thinking\"}},"
        "  {\"op\":\"replace\",\"path\":[\"turns\",0,\"items\",2,\"text\"],\"value\":\"hello world\"},"
        "  {\"op\":\"add\",\"path\":[\"turns\",1],\"value\":{\"id\":\"t2\",\"items\":[]}},"
        "  {\"op\":\"remove\",\"path\":[\"turns\",0,\"items\",0]}"
        "]";
    yyjson_doc *pdoc = yyjson_read(patches_json, strlen(patches_json), 0);
    CHECK(pdoc != NULL, "parse patches_json failed");
    CHECK(immer_apply_patches(mdoc, &root, yyjson_doc_get_root(pdoc)), "immer_apply_patches failed");
    yyjson_doc_free(pdoc);

    CHECK(strcmp(yyjson_mut_get_str(yyjson_mut_obj_get(root, "title")), "Updated") == 0, "title replace mismatch");
    CHECK(yyjson_mut_obj_get(root, "status") == NULL, "status remove failed");
    yyjson_mut_val *meta = yyjson_mut_obj_get(root, "meta");
    CHECK(meta != NULL && yyjson_mut_get_bool(yyjson_mut_obj_get(meta, "live")) == true, "meta add failed");

    yyjson_mut_val *turns = yyjson_mut_obj_get(root, "turns");
    CHECK(yyjson_mut_arr_size(turns) == 2, "turns array should have 2 elements");
    yyjson_mut_val *t0_items = yyjson_mut_obj_get(yyjson_mut_arr_get(turns, 0), "items");
    CHECK(yyjson_mut_arr_size(t0_items) == 2, "t0 items should have 2 elements after add+insert+remove");
    CHECK(strcmp(yyjson_mut_get_str(yyjson_mut_obj_get(yyjson_mut_arr_get(t0_items, 0), "k")), "reasoning") == 0,
          "item[0] should be reasoning");
    CHECK(strcmp(yyjson_mut_get_str(yyjson_mut_obj_get(yyjson_mut_arr_get(t0_items, 1), "text")), "hello world") == 0,
          "item[1] text replace mismatch");

    /* Array length shrink */
    const char *len_patch = "{\"op\":\"replace\",\"path\":[\"turns\",\"length\"],\"value\":1}";
    yyjson_doc *ldoc = yyjson_read(len_patch, strlen(len_patch), 0);
    CHECK(immer_apply_patch(mdoc, &root, yyjson_doc_get_root(ldoc)), "array length shrink failed");
    yyjson_doc_free(ldoc);
    CHECK(yyjson_mut_arr_size(yyjson_mut_obj_get(root, "turns")) == 1, "array length shrink count mismatch");

    /* Invalid out-of-bounds remove must fail gracefully */
    const char *bad_patch = "{\"op\":\"remove\",\"path\":[\"turns\",99]}";
    yyjson_doc *bdoc = yyjson_read(bad_patch, strlen(bad_patch), 0);
    CHECK(!immer_apply_patch(mdoc, &root, yyjson_doc_get_root(bdoc)), "out-of-bounds remove should fail");
    yyjson_doc_free(bdoc);

    /* Root replace */
    const char *root_patch = "{\"op\":\"replace\",\"path\":[],\"value\":{\"reset\":42}}";
    yyjson_doc *rdoc = yyjson_read(root_patch, strlen(root_patch), 0);
    CHECK(immer_apply_patch(mdoc, &root, yyjson_doc_get_root(rdoc)), "root replace failed");
    yyjson_doc_free(rdoc);
    CHECK(yyjson_mut_get_int(yyjson_mut_obj_get(root, "reset")) == 42, "root replace value mismatch");

    yyjson_mut_doc_free(mdoc);
}

/* 5. TLS ECDSA P-256 generation, SPKI SHA-256 pin verification, persistence & lost-key safety */
static void test_tls_spki_pin(void) {
    char dir_tmpl[256];
    char *dir = test_make_tmpdir("relay_test_tls", dir_tmpl);
    CHECK(dir != NULL, "mkdtemp tls failed");

    const char *sans[] = {"127.0.0.1", "192.168.1.50", "localhost"};
    TlsContext *ctx1 = NULL;
    char pin1[65];
    memset(pin1, 0, sizeof(pin1));
    RelayStatus st = tls_create(dir, sans, 3, &ctx1, pin1);
    CHECK(st == STATUS_OK && ctx1 != NULL, "tls_create failed");
    CHECK(tls_ssl_ctx(ctx1) != NULL, "tls_ssl_ctx returned NULL");
    CHECK(strlen(pin1) == 64, "pin1 must be 64 hex chars");

    char cert_path[512], key_path[512];
    snprintf(cert_path, sizeof(cert_path), "%s/cert.pem", dir);
    snprintf(key_path, sizeof(key_path), "%s/key.pem", dir);

    char expected_pin[65];
    CHECK(compute_cert_spki_sha256_hex(cert_path, expected_pin), "OpenSSL SPKI extraction failed");
    CHECK(strcmp(pin1, expected_pin) == 0, "TLS SPKI pin mismatch vs cert.pem X509_PUBKEY SHA-256");

    /* Verify exported tls_x509_spki_pin_hex helper matches byte-for-byte */
    FILE *cf = fopen(cert_path, "rb");
    CHECK(cf != NULL, "fopen cert.pem failed");
    X509 *loaded_cert = PEM_read_X509(cf, NULL, NULL, NULL);
    fclose(cf);
    CHECK(loaded_cert != NULL, "PEM_read_X509 failed");
    char exported_pin[65];
    memset(exported_pin, 0, sizeof(exported_pin));
    CHECK(tls_x509_spki_pin_hex(loaded_cert, exported_pin), "tls_x509_spki_pin_hex failed");
    CHECK(strcmp(exported_pin, pin1) == 0, "tls_x509_spki_pin_hex mismatch");
    CHECK(!tls_x509_spki_pin_hex(NULL, exported_pin), "tls_x509_spki_pin_hex must reject NULL cert");
    CHECK(!tls_x509_spki_pin_hex(loaded_cert, NULL), "tls_x509_spki_pin_hex must reject NULL out_pin");
    X509_free(loaded_cert);

    tls_destroy(ctx1);

    /* Reload must preserve exact SPKI pin */
    TlsContext *ctx2 = NULL;
    char pin2[65];
    st = tls_create(dir, sans, 3, &ctx2, pin2);
    CHECK(st == STATUS_OK && ctx2 != NULL, "tls_create reload failed");
    CHECK(strcmp(pin1, pin2) == 0, "reloaded TLS SPKI pin changed");
    tls_destroy(ctx2);

    /* Removing key.pem while cert.pem exists must fail safely (never silently rotate identity) */
    CHECK(unlink(key_path) == 0, "unlink key.pem failed");
    TlsContext *ctx3 = NULL;
    char pin3[65];
    st = tls_create(dir, sans, 3, &ctx3, pin3);
    CHECK(st != STATUS_OK && ctx3 == NULL, "tls_create must fail when key.pem is missing but cert.pem exists");

    unlink(cert_path);
    rmdir(dir);
}

/* 6. Pairing URI builder & Embedded WebFS */
static void test_pairing_and_webfs(void) {
    char link[2048];
    const char *urls_http[] = {"http://100.67.66.88:8788", "http://192.168.1.101:8788"};
    CHECK(pairing_build_link("Work Mac", urls_http, 2, "tok12345", "", link, sizeof(link)) == STATUS_OK,
          "pairing_build_link http failed");
    CHECK(strncmp(link, "fastcontrol://pair?", 19) == 0, "pairing scheme bad");
    /* Private LAN should be preferred over Tailscale as primary url= */
    CHECK(strstr(link, "url=http%3A%2F%2F192.168.1.101%3A8788") != NULL ||
          strstr(link, "url=http%3a%2f%2f192.168.1.101%3a8788") != NULL,
          "LAN URL should be preferred primary");
    CHECK(strstr(link, "t=tok12345") != NULL, "token missing in pairing URI");
    CHECK(strstr(link, "alts=") != NULL, "alts missing for multi-URL pairing");
#if defined(__APPLE__)
    CHECK(strstr(link, "&platform=darwin") != NULL, "darwin platform missing in pairing URI");
#elif defined(_WIN32)
    CHECK(strstr(link, "&platform=windows") != NULL, "windows platform missing in pairing URI");
#else
    CHECK(strstr(link, "&platform=linux") != NULL, "linux platform missing in pairing URI");
#endif

    const char *urls_tls[] = {"http://127.0.0.1:8788", "https://100.67.66.88:8788", "https://192.168.1.101:8788"};
    const char *pin = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    CHECK(pairing_build_link("Work Mac", urls_tls, 3, "tok12345", pin, link, sizeof(link)) == STATUS_OK,
          "pairing_build_link tls failed");
    CHECK(strstr(link, "pin=0123456789abcdef") != NULL, "pin missing in TLS pairing URI");
    CHECK(strstr(link, "127.0.0.1") == NULL, "http URL must be excluded when TLS pin is set");

    /* Empty / all-invalid URLs must fail */
    const char *bad_urls[] = {"ftp://bad.host/x"};
    CHECK(pairing_build_link("Work Mac", bad_urls, 1, "tok", "", link, sizeof(link)) != STATUS_OK,
          "invalid URL list should fail");

    /* Embedded WebFS lookups */
    const uint8_t *bytes = NULL;
    size_t blen = 0;
    const char *mime = NULL;
    CHECK(webfs_lookup("/", &bytes, &blen, &mime) && bytes && blen > 100 && strstr(mime, "text/html"),
          "webfs lookup / failed");
    CHECK(webfs_lookup("/app.js", &bytes, &blen, &mime) && bytes && blen > 100, "webfs lookup /app.js failed");
    CHECK(!webfs_lookup("/../etc/passwd", &bytes, &blen, &mime), "webfs must reject traversal");
    CHECK(!webfs_lookup("/nonexistent_xyz.abc", &bytes, &blen, &mime), "webfs must reject missing file");
}

/* 7. Codex rollout JSONL parsing */
static void test_codex_rollout_parser(void) {
    char dir_tmpl[256];
    char *dir = test_make_tmpdir("relay_test_codex", dir_tmpl);
    CHECK(dir != NULL, "mkdtemp codex failed");
    char path[512];
    snprintf(path, sizeof(path), "%s/rollout.jsonl", dir);

    const char *jsonl =
        "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\",\"turn_id\":\"turn-1\",\"started_at\":1735000000,\"model_context_window\":200000}}\n"
        "{\"type\":\"event_msg\",\"payload\":{\"type\":\"item_completed\",\"turn_id\":\"turn-1\",\"item\":{\"id\":\"u1\",\"type\":\"user_message\",\"content\":[{\"type\":\"text\",\"text\":\"Fix the build\"}]}}}\n"
        "{\"type\":\"event_msg\",\"payload\":{\"type\":\"item_completed\",\"turn_id\":\"turn-1\",\"item\":{\"id\":\"c1\",\"type\":\"command_execution\",\"command\":\"/bin/zsh -lc 'ls -la'\",\"aggregated_output\":\"ok\\n\",\"exit_code\":0,\"status\":\"completed\"}}}\n"
        "{\"type\":\"event_msg\",\"payload\":{\"type\":\"item_completed\",\"turn_id\":\"turn-1\",\"item\":{\"id\":\"a1\",\"type\":\"agent_message\",\"text\":\"Build is fixed.\"}}}\n"
        "{\"type\":\"event_msg\",\"payload\":{\"type\":\"token_count\",\"info\":{\"last_token_usage\":{\"input_tokens\":4200},\"model_context_window\":200000}}}\n"
        "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_complete\",\"turn_id\":\"turn-1\",\"duration_ms\":1250}}\n"
        "not valid json line that must be skipped cleanly\n"
        "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_started\",\"turn_id\":\"turn-2\",\"started_at\":1735000100}}\n"
        "{\"type\":\"event_msg\",\"payload\":{\"type\":\"item_completed\",\"turn_id\":\"turn-2\",\"item\":{\"id\":\"u2\",\"type\":\"user_message\",\"content\":[{\"type\":\"text\",\"text\":\"Run tests\"}]}}}\n"
        "{\"type\":\"event_msg\",\"payload\":{\"type\":\"task_complete\",\"turn_id\":\"turn-2\",\"duration_ms\":500}}\n";
    CHECK(write_text_file(path, jsonl), "write codex rollout failed");

    size_t len = 0;
    char *out = rollout_parse_file_json(path, 15, &len);
    CHECK(out != NULL && len > 0, "rollout_parse_file_json returned NULL");
    yyjson_doc *doc = yyjson_read(out, len, 0);
    free(out);
    CHECK(doc != NULL, "codex rollout output is not valid JSON");
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *turns = yyjson_obj_get(root, "turns");
    CHECK(turns != NULL && yyjson_is_arr(turns) && yyjson_arr_size(turns) == 2,
          "codex rollout expected 2 turns");
    yyjson_val *t0 = yyjson_arr_get(turns, 0);
    CHECK(yyjson_arr_size(yyjson_obj_get(t0, "items")) >= 2, "turn 0 should have parsed items");
    yyjson_doc_free(doc);

    /* Window pagination check */
    out = rollout_parse_file_json(path, 1, &len);
    CHECK(out != NULL, "window=1 parse failed");
    doc = yyjson_read(out, len, 0);
    free(out);
    CHECK(doc != NULL, "window=1 invalid JSON");
    turns = yyjson_obj_get(yyjson_doc_get_root(doc), "turns");
    CHECK(turns != NULL && yyjson_arr_size(turns) == 1, "window=1 should return 1 turn");
    yyjson_doc_free(doc);

    unlink(path);
    rmdir(dir);
}

/* 8. Claude transcript JSONL parsing */
static void test_claude_transcript_parser(void) {
    char dir_tmpl[256];
    char *dir = test_make_tmpdir("relay_test_claude", dir_tmpl);
    CHECK(dir != NULL, "mkdtemp claude failed");
    char path[512];
    snprintf(path, sizeof(path), "%s/11111111-2222-3333-4444-555555555555.jsonl", dir);

    const char *jsonl =
        "{\"type\":\"custom-title\",\"customTitle\":\"C17 Parity Check\"}\n"
        "{\"type\":\"permission-mode\",\"permissionMode\":\"acceptEdits\"}\n"
        "{\"type\":\"cost-state\",\"modelUsage\":{\"claude-sonnet-4-6\":{\"contextWindow\":200000}}}\n"
        "{\"type\":\"user\",\"uuid\":\"u1\",\"cwd\":\"/tmp/proj\",\"gitBranch\":\"main\",\"timestamp\":\"2026-12-27T10:00:00Z\",\"message\":{\"role\":\"user\",\"content\":\"Check tests\"}}\n"
        "{\"type\":\"assistant\",\"uuid\":\"a1\",\"message\":{\"id\":\"msg_1\",\"model\":\"claude-sonnet-4-6\",\"usage\":{\"input_tokens\":1000,\"cache_read_input_tokens\":500,\"cache_creation_input_tokens\":200},\"content\":[{\"type\":\"thinking\",\"thinking\":\"Let me run tests.\"},{\"type\":\"tool_use\",\"id\":\"tu_1\",\"name\":\"Bash\",\"input\":{\"command\":\"echo hi\",\"description\":\"Print hi\"}},{\"type\":\"text\",\"text\":\"Running command.\"}]}}\n"
        "{\"type\":\"user\",\"uuid\":\"u1r\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"tool_result\",\"tool_use_id\":\"tu_1\",\"content\":\"hi\\n\",\"is_error\":false}]},\"toolUseResult\":{\"exitCode\":0}}\n"
        "{\"type\":\"system\",\"subtype\":\"turn_duration\",\"durationMs\":910}\n"
        "{\"type\":\"user\",\"uuid\":\"side\",\"isSidechain\":true,\"message\":{\"role\":\"user\",\"content\":\"ignored sidechain\"}}\n"
        "{broken json line\n"
        "{\"type\":\"user\",\"uuid\":\"u2\",\"cwd\":\"/tmp/proj\",\"timestamp\":\"2026-12-27T10:01:00Z\",\"message\":{\"role\":\"user\",\"content\":\"Second turn\"}}\n"
        "{\"type\":\"assistant\",\"uuid\":\"a2\",\"message\":{\"id\":\"msg_2\",\"model\":\"claude-sonnet-4-6\",\"content\":[{\"type\":\"text\",\"text\":\"Done.\"}]}}\n";
    CHECK(write_text_file(path, jsonl), "write claude transcript failed");

    size_t len = 0;
    char *out = claude_transcript_parse_file_json(path, 15, &len);
    CHECK(out != NULL && len > 0, "claude_transcript_parse_file_json returned NULL");
    yyjson_doc *doc = yyjson_read(out, len, 0);
    free(out);
    CHECK(doc != NULL, "claude transcript output not valid JSON");
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *meta = yyjson_obj_get(root, "meta");
    yyjson_val *turns = yyjson_obj_get(root, "turns");
    CHECK(meta != NULL && turns != NULL && yyjson_is_arr(turns), "claude transcript missing meta/turns");
    CHECK(strcmp(yyjson_get_str(yyjson_obj_get(meta, "title")), "C17 Parity Check") == 0, "claude title mismatch");
    CHECK(strcmp(yyjson_get_str(yyjson_obj_get(meta, "cwd")), "/tmp/proj") == 0, "claude cwd mismatch");
    CHECK(strcmp(yyjson_get_str(yyjson_obj_get(meta, "branch")), "main") == 0, "claude branch mismatch");
    CHECK(yyjson_arr_size(turns) == 2, "claude transcript should have 2 turns (sidechain ignored)");
    yyjson_doc_free(doc);

    /* Window=1 check */
    out = claude_transcript_parse_file_json(path, 1, &len);
    CHECK(out != NULL, "claude window=1 failed");
    doc = yyjson_read(out, len, 0);
    free(out);
    CHECK(doc != NULL, "claude window=1 invalid JSON");
    turns = yyjson_obj_get(yyjson_doc_get_root(doc), "turns");
    CHECK(turns != NULL && yyjson_arr_size(turns) == 1, "claude window=1 expected 1 turn");
    yyjson_doc_free(doc);

    unlink(path);
    rmdir(dir);
}

/* 9. Multithreaded concurrency stress test (hub attach/push/broadcast/detach + pure helpers) */
typedef struct DummyWsCtx {
    pthread_mutex_t mu;
    int sent_count;
    int closed;
} DummyWsCtx;

static void dummy_ws_send(void *ws_ctx, const char *json_utf8, size_t len) {
    DummyWsCtx *d = (DummyWsCtx *)ws_ctx;
    (void)json_utf8;
    (void)len;
    pthread_mutex_lock(&d->mu);
    d->sent_count++;
    pthread_mutex_unlock(&d->mu);
}

static void dummy_ws_close(void *ws_ctx) {
    DummyWsCtx *d = (DummyWsCtx *)ws_ctx;
    pthread_mutex_lock(&d->mu);
    d->closed++;
    pthread_mutex_unlock(&d->mu);
}

typedef struct WorkerArg {
    Hub *hub;
    int id;
    int ok;
} WorkerArg;

static void *concurrency_worker(void *arg) {
    WorkerArg *wa = (WorkerArg *)arg;
    wa->ok = 1;
    for (int iter = 0; iter < 40; iter++) {
        char accept[32];
        if (!ws_compute_accept_key("dGhlIHNhbXBsZSBub25jZQ==", accept) ||
            strcmp(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != 0) {
            wa->ok = 0;
            return NULL;
        }
        uint8_t buf[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        const uint8_t mask[4] = {0xAA, 0x55, 0x11, 0xEE};
        ws_unmask_payload(buf, sizeof(buf), mask);
        ws_unmask_payload(buf, sizeof(buf), mask);
        if (buf[0] != 1 || buf[15] != 16) {
            wa->ok = 0;
            return NULL;
        }
        const uint8_t *wb = NULL;
        size_t wlen = 0;
        const char *wmime = NULL;
        if (!webfs_lookup("/", &wb, &wlen, &wmime)) {
            wa->ok = 0;
            return NULL;
        }
        if (iter % 10 == 0) {
            DummyWsCtx ctx;
            pthread_mutex_init(&ctx.mu, NULL);
            ctx.sent_count = 0;
            ctx.closed = 0;
            Client *c = hub_client_attach(wa->hub, &ctx, dummy_ws_send, dummy_ws_close, (wa->id & 1) != 0);
            if (!c) {
                pthread_mutex_destroy(&ctx.mu);
                wa->ok = 0;
                return NULL;
            }
            const char *ping_msg = "{\"op\":\"ping\"}";
            hub_handle_ws_message(wa->hub, c, ping_msg, strlen(ping_msg));
            const char *bmsg = "{\"t\":\"event\",\"kind\":\"started\",\"id\":\"t1\",\"title\":\"test\"}";
            hub_broadcast_events(wa->hub, bmsg, strlen(bmsg));
            hub_client_detach(wa->hub, c);
            pthread_mutex_destroy(&ctx.mu);
        }
    }
    return NULL;
}

static void test_concurrency_tsan(void) {
    RelayConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = 8799;
    snprintf(cfg.bind_spec, sizeof(cfg.bind_spec), "127.0.0.1");
    snprintf(cfg.home_dir, sizeof(cfg.home_dir), "%s/relay_test_nohome", test_tmp_root());
    snprintf(cfg.host_name, sizeof(cfg.host_name), "test-host");
    snprintf(cfg.token, sizeof(cfg.token), "0123456789abcdef0123456789abcdef");

    Hub *hub = hub_create(&cfg);
    CHECK(hub != NULL, "hub_create failed");

    const char *urls[] = {"http://127.0.0.1:8799"};
    hub_set_addresses(hub, urls, 1, "");

    pthread_t threads[4];
    WorkerArg args[4];
    for (int i = 0; i < 4; i++) {
        args[i].hub = hub;
        args[i].id = i;
        args[i].ok = 0;
        CHECK(pthread_create(&threads[i], NULL, concurrency_worker, &args[i]) == 0, "pthread_create failed");
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(threads[i], NULL);
        CHECK(args[i].ok == 1, "concurrency worker reported failure");
    }

    hub_destroy(hub);
}

/* 10. RFC 7692 permessage-deflate negotiation, codec, zip-bomb cap & wire framing */
static void test_sleep_ms(unsigned int ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

static bool ws_test_write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += (size_t)n;
    }
    return true;
}

static bool ws_test_read_exact(int fd, uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = recv(fd, buf + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += (size_t)n;
    }
    return true;
}

static bool ws_test_send_masked_frame(
    int fd,
    bool fin,
    bool rsv1,
    uint8_t opcode,
    const uint8_t *payload,
    size_t payload_len
) {
    uint8_t hdr[14];
    size_t hlen = 0u;
    hdr[0] = (uint8_t)((fin ? 0x80u : 0x00u) | (rsv1 ? 0x40u : 0x00u) | (opcode & 0x0Fu));
    if (payload_len < 126u) {
        hdr[1] = (uint8_t)(0x80u | payload_len);
        hlen = 2u;
    } else if (payload_len <= 65535u) {
        hdr[1] = (uint8_t)(0x80u | 126u);
        hdr[2] = (uint8_t)((payload_len >> 8) & 0xFFu);
        hdr[3] = (uint8_t)(payload_len & 0xFFu);
        hlen = 4u;
    } else {
        hdr[1] = (uint8_t)(0x80u | 127u);
        uint64_t plen = (uint64_t)payload_len;
        for (int i = 0; i < 8; i++) {
            hdr[2 + i] = (uint8_t)((plen >> (56 - i * 8)) & 0xFFu);
        }
        hlen = 10u;
    }
    const uint8_t mask[4] = { 0x37u, 0xfau, 0x21u, 0x3du };
    memcpy(hdr + hlen, mask, 4u);
    hlen += 4u;
    if (!ws_test_write_all(fd, hdr, hlen)) {
        return false;
    }
    if (payload_len == 0u) {
        return true;
    }
    uint8_t *masked = (uint8_t *)malloc(payload_len);
    if (!masked) {
        return false;
    }
    for (size_t i = 0u; i < payload_len; i++) {
        masked[i] = (uint8_t)(payload[i] ^ mask[i & 3u]);
    }
    bool ok = ws_test_write_all(fd, masked, payload_len);
    free(masked);
    return ok;
}

static bool ws_test_read_frame(
    int fd,
    uint8_t *out_opcode,
    bool *out_rsv1,
    uint8_t **out_payload,
    size_t *out_len
) {
    *out_payload = NULL;
    *out_len = 0u;
    uint8_t hdr[2];
    if (!ws_test_read_exact(fd, hdr, 2u)) {
        return false;
    }
    *out_rsv1 = (hdr[0] & 0x40u) != 0;
    *out_opcode = (uint8_t)(hdr[0] & 0x0Fu);
    uint64_t plen = (uint64_t)(hdr[1] & 0x7Fu);
    if (plen == 126u) {
        uint8_t ext[2];
        if (!ws_test_read_exact(fd, ext, 2u)) {
            return false;
        }
        plen = ((uint64_t)ext[0] << 8) | (uint64_t)ext[1];
    } else if (plen == 127u) {
        uint8_t ext[8];
        if (!ws_test_read_exact(fd, ext, 8u)) {
            return false;
        }
        plen = 0u;
        for (int i = 0; i < 8; i++) {
            plen = (plen << 8) | (uint64_t)ext[i];
        }
    }
    if (plen > MAX_WS_MSG_BYTES) {
        return false;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)plen + 1u);
    if (!buf) {
        return false;
    }
    if (plen > 0u && !ws_test_read_exact(fd, buf, (size_t)plen)) {
        free(buf);
        return false;
    }
    buf[plen] = '\0';
    *out_payload = buf;
    *out_len = (size_t)plen;
    return true;
}

static bool ws_test_read_http_headers(int fd, char *out, size_t cap) {
    size_t used = 0u;
    while (used + 1u < cap) {
        uint8_t b = 0u;
        if (!ws_test_read_exact(fd, &b, 1u)) {
            return false;
        }
        out[used++] = (char)b;
        out[used] = '\0';
        if (used >= 4u &&
            out[used - 4u] == '\r' && out[used - 3u] == '\n' &&
            out[used - 2u] == '\r' && out[used - 1u] == '\n') {
            return true;
        }
    }
    return false;
}

typedef struct WsServerThreadArg {
    Hub *hub;
    int fd;
    const char *extensions;
    atomic_int *stop_flag;
} WsServerThreadArg;

static void *ws_server_thread_fn(void *arg) {
    WsServerThreadArg *a = (WsServerThreadArg *)arg;
    ws_serve_connection_ex(
        a->hub, a->fd, NULL, "dGhlIHNhbXBsZSBub25jZQ==", a->extensions,
        false, NULL, 0u, a->stop_flag
    );
    return NULL;
}

static void test_ws_permessage_deflate(void) {
    /* 1. Extension negotiation matrix */
    char hdr[128];
    const char *expected = "permessage-deflate; server_no_context_takeover; client_no_context_takeover";
    CHECK(!ws_negotiate_deflate(NULL, hdr, sizeof(hdr)), "NULL extensions must decline");
    CHECK(!ws_negotiate_deflate("", hdr, sizeof(hdr)), "empty extensions must decline");
    CHECK(!ws_negotiate_deflate("x-custom-ext", hdr, sizeof(hdr)), "unknown ext must decline");
    CHECK(ws_negotiate_deflate("permessage-deflate", hdr, sizeof(hdr)) && strcmp(hdr, expected) == 0,
          "bare permessage-deflate must negotiate");
    CHECK(ws_negotiate_deflate("permessage-deflate; client_max_window_bits", hdr, sizeof(hdr)) &&
          strcmp(hdr, expected) == 0, "browser client_max_window_bits must negotiate");
    CHECK(ws_negotiate_deflate("permessage-deflate; client_max_window_bits=12; server_max_window_bits=\"15\"",
                                  hdr, sizeof(hdr)) && strcmp(hdr, expected) == 0,
          "explicit window bits 12/15 must negotiate");
    CHECK(!ws_negotiate_deflate("permessage-deflate; server_max_window_bits=12", hdr, sizeof(hdr)),
          "server_max_window_bits < 15 must decline");
    CHECK(ws_negotiate_deflate(
              "permessage-deflate; server_max_window_bits=12, permessage-deflate; client_max_window_bits",
              hdr, sizeof(hdr)) && strcmp(hdr, expected) == 0,
          "fallback second offer must negotiate");
    CHECK(!ws_negotiate_deflate("permessage-deflate; bogus_param=1", hdr, sizeof(hdr)),
          "unknown parameter must decline");
    CHECK(!ws_negotiate_deflate("permessage-deflate; server_no_context_takeover=1", hdr, sizeof(hdr)),
          "valued server_no_context_takeover must decline");
    CHECK(!ws_negotiate_deflate("permessage-deflate; client_max_window_bits; client_max_window_bits",
                                   hdr, sizeof(hdr)),
          "duplicate parameter must decline");

    /* 2. Compress/decompress roundtrip & trailing 00 00 ff ff stripping */
    StrBuf json_payload;
    strbuf_init(&json_payload);
    CHECK(strbuf_append_str(&json_payload, "{\"t\":\"threads\",\"items\":["), "buf init failed");
    for (int i = 0; i < 120; i++) {
        char item[128];
        snprintf(item, sizeof(item), "%s{\"id\":\"thread-%03d\",\"title\":\"Repeated FastControl Thread Payload\"}",
                 i > 0 ? "," : "", i);
        CHECK(strbuf_append_str(&json_payload, item), "buf append failed");
    }
    CHECK(strbuf_append_str(&json_payload, "]}"), "buf close failed");

    uint8_t *comp = NULL;
    size_t comp_len = 0u;
    CHECK(ws_deflate_compress((const uint8_t *)json_payload.data, json_payload.len, &comp, &comp_len),
          "deflate compress failed");
    CHECK(comp != NULL && comp_len > 0u && comp_len < json_payload.len / 4u,
          "compressible JSON should shrink >4x");
    bool has_raw_tail = (comp_len >= 4u &&
                         comp[comp_len - 4u] == 0x00u && comp[comp_len - 3u] == 0x00u &&
                         comp[comp_len - 2u] == 0xffu && comp[comp_len - 1u] == 0xffu);
    CHECK(!has_raw_tail, "trailing 00 00 ff ff marker must be stripped per RFC 7692");

    uint8_t *decomp = NULL;
    size_t decomp_len = 0u;
    CHECK(ws_deflate_decompress(comp, comp_len, MAX_WS_MSG_BYTES, &decomp, &decomp_len) == 0,
          "deflate decompress failed");
    CHECK(decomp != NULL && decomp_len == json_payload.len &&
          memcmp(decomp, json_payload.data, json_payload.len) == 0,
          "roundtrip payload mismatch");
    free(comp);
    free(decomp);
    strbuf_free(&json_payload);

    /* Empty message RFC 7692 Section 7.2.3.6 roundtrip */
    comp = NULL;
    comp_len = 0u;
    CHECK(ws_deflate_compress((const uint8_t *)"", 0u, &comp, &comp_len), "empty compress failed");
    CHECK(comp != NULL && comp_len == 1u && comp[0] == 0x00u, "empty compressed payload must be single 0x00 byte");
    decomp = NULL;
    decomp_len = 0u;
    CHECK(ws_deflate_decompress(comp, comp_len, MAX_WS_MSG_BYTES, &decomp, &decomp_len) == 0 &&
          decomp != NULL && decomp_len == 0u,
          "empty decompress failed");
    free(comp);
    free(decomp);

    /* Small incompressible pseudo-random payload roundtrip */
    uint8_t rnd[64];
    uint32_t seed = 0x12345678u;
    for (size_t i = 0u; i < sizeof(rnd); i++) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        rnd[i] = (uint8_t)(seed & 0xFFu);
    }
    comp = NULL;
    comp_len = 0u;
    CHECK(ws_deflate_compress(rnd, sizeof(rnd), &comp, &comp_len), "small random compress failed");
    CHECK(comp_len >= sizeof(rnd), "incompressible small payload should not shrink");
    decomp = NULL;
    decomp_len = 0u;
    CHECK(ws_deflate_decompress(comp, comp_len, MAX_WS_MSG_BYTES, &decomp, &decomp_len) == 0 &&
          decomp_len == sizeof(rnd) && memcmp(decomp, rnd, sizeof(rnd)) == 0,
          "small random roundtrip mismatch");
    free(comp);
    free(decomp);

    /* Exact boundary (max_out_bytes) succeeds, max_out_bytes + 1 fails with 1009 */
    uint8_t exact_in[4096];
    memset(exact_in, 'Z', sizeof(exact_in));
    comp = NULL;
    comp_len = 0u;
    CHECK(ws_deflate_compress(exact_in, sizeof(exact_in), &comp, &comp_len), "exact boundary compress failed");
    decomp = NULL;
    decomp_len = 0u;
    CHECK(ws_deflate_decompress(comp, comp_len, sizeof(exact_in), &decomp, &decomp_len) == 0 &&
          decomp_len == sizeof(exact_in),
          "exact max_out_bytes payload must succeed");
    free(decomp);
    decomp = NULL;
    decomp_len = 0u;
    CHECK(ws_deflate_decompress(comp, comp_len, sizeof(exact_in) - 1u, &decomp, &decomp_len) == 1009 &&
          decomp == NULL,
          "max_out_bytes + 1 must fail with 1009");
    free(comp);

    /* Zip bomb: 2 MiB of 'A' compresses to ~2 KiB, must be rejected at MAX_WS_MSG_BYTES with 1009 */
    size_t bomb_raw_len = MAX_WS_MSG_BYTES * 2u;
    uint8_t *bomb_raw = (uint8_t *)malloc(bomb_raw_len);
    CHECK(bomb_raw != NULL, "bomb alloc failed");
    memset(bomb_raw, 'A', bomb_raw_len);
    uint8_t *bomb_comp = NULL;
    size_t bomb_comp_len = 0u;
    CHECK(ws_deflate_compress(bomb_raw, bomb_raw_len, &bomb_comp, &bomb_comp_len), "bomb compress failed");
    free(bomb_raw);
    CHECK(bomb_comp_len < 16384u, "zip bomb should compress tightly");
    decomp = NULL;
    decomp_len = 0u;
    CHECK(ws_deflate_decompress(bomb_comp, bomb_comp_len, MAX_WS_MSG_BYTES, &decomp, &decomp_len) == 1009 &&
          decomp == NULL,
          "zip bomb must be rejected with WS close 1009");

    /* Malformed deflate stream must fail with 1007 */
    const uint8_t bad_deflate[4] = { 0xffu, 0xffu, 0xffu, 0xffu };
    CHECK(ws_deflate_decompress(bad_deflate, sizeof(bad_deflate), MAX_WS_MSG_BYTES, &decomp, &decomp_len) == 1007,
          "corrupt deflate bytes must fail with 1007");
    CHECK(ws_deflate_decompress(bad_deflate, 0u, MAX_WS_MSG_BYTES, &decomp, &decomp_len) == 1007,
          "zero-length compressed stream must fail with 1007");

    /* 3. Live end-to-end wire test over socketpair (negotiated deflate + fragmentation + zip-bomb 1009) */
    RelayConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = 8799;
    snprintf(cfg.bind_spec, sizeof(cfg.bind_spec), "127.0.0.1");
    snprintf(cfg.home_dir, sizeof(cfg.home_dir), "%s/relay_test_nohome", test_tmp_root());
    snprintf(cfg.host_name, sizeof(cfg.host_name), "test-ws");
    snprintf(cfg.token, sizeof(cfg.token), "0123456789abcdef0123456789abcdef");

    Hub *hub = hub_create(&cfg);
    CHECK(hub != NULL, "hub_create failed");

    int fds[2] = { -1, -1 };
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair failed");
    struct timeval tv = { 2, 0 };
    (void)setsockopt(fds[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fds[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    atomic_int stop_flag;
    atomic_init(&stop_flag, 0);
    WsServerThreadArg sarg = { hub, fds[1], "permessage-deflate; client_max_window_bits", &stop_flag };
    pthread_t sth;
    CHECK(pthread_create(&sth, NULL, ws_server_thread_fn, &sarg) == 0, "pthread_create ws server failed");

    char hs_resp[1024];
    bool wire_ok = ws_test_read_http_headers(fds[0], hs_resp, sizeof(hs_resp));
    CHECK(wire_ok, "failed to read 101 handshake");
    CHECK(strstr(hs_resp, "101 Switching Protocols") != NULL, "missing 101 status");
    CHECK(strstr(hs_resp, "Sec-WebSocket-Extensions: permessage-deflate; server_no_context_takeover; client_no_context_takeover") != NULL,
          "missing negotiated Sec-WebSocket-Extensions header");

    /* Drain initial hello frame */
    uint8_t f_op = 0u;
    bool f_rsv1 = false;
    uint8_t *f_body = NULL;
    size_t f_len = 0u;
    CHECK(ws_test_read_frame(fds[0], &f_op, &f_rsv1, &f_body, &f_len) && f_op == 0x01u,
          "failed to read initial hello frame");
    if (f_rsv1) {
        uint8_t *hdec = NULL;
        size_t hdec_len = 0u;
        CHECK(ws_deflate_decompress(f_body, f_len, MAX_WS_MSG_BYTES, &hdec, &hdec_len) == 0,
              "hello decompress failed");
        CHECK(strstr((const char *)hdec, "\"hello\"") != NULL, "hello frame missing t:hello");
        free(hdec);
    } else {
        CHECK(strstr((const char *)f_body, "\"hello\"") != NULL, "hello frame missing t:hello");
    }
    free(f_body);

    /* Verify outbound >= 256 byte broadcast is compressed with RSV1 set */
    StrBuf big_bcast;
    strbuf_init(&big_bcast);
    CHECK(strbuf_append_str(&big_bcast, "{\"t\":\"event\",\"data\":\""), "big_bcast init failed");
    for (int i = 0; i < 64; i++) {
        CHECK(strbuf_append_str(&big_bcast, "fastcontrolompress-test-"), "big_bcast append failed");
    }
    CHECK(strbuf_append_str(&big_bcast, "\"}"), "big_bcast end failed");
    hub_broadcast_all(hub, big_bcast.data, big_bcast.len);

    bool saw_event = false;
    for (int tries = 0; tries < 4; tries++) {
        f_body = NULL;
        CHECK(ws_test_read_frame(fds[0], &f_op, &f_rsv1, &f_body, &f_len), "failed to read compressed broadcast");
        if (f_op == 0x01u && !f_rsv1 && f_body && strstr((const char *)f_body, "\"threads\"") != NULL) {
            free(f_body);
            continue;
        }
        CHECK(f_op == 0x01u && f_rsv1 && f_len < big_bcast.len,
              "outbound >=256B compressible frame must set RSV1 and shrink");
        decomp = NULL;
        decomp_len = 0u;
        CHECK(ws_deflate_decompress(f_body, f_len, MAX_WS_MSG_BYTES, &decomp, &decomp_len) == 0 &&
              decomp_len == big_bcast.len && memcmp(decomp, big_bcast.data, big_bcast.len) == 0,
              "decompressed outbound broadcast mismatch");
        free(decomp);
        free(f_body);
        saw_event = true;
        break;
    }
    CHECK(saw_event, "never received compressed outbound event broadcast");
    strbuf_free(&big_bcast);

    /* Verify fragmented compressed inbound message (RSV1 on first fragment only) */
    const char *ping_json = "{\"op\":\"ping\"}";
    uint8_t *ping_comp = NULL;
    size_t ping_comp_len = 0u;
    CHECK(ws_deflate_compress((const uint8_t *)ping_json, strlen(ping_json), &ping_comp, &ping_comp_len) &&
          ping_comp_len >= 2u, "ping compress failed");
    size_t split = ping_comp_len / 2u;
    CHECK(ws_test_send_masked_frame(fds[0], false, true, 0x01u, ping_comp, split), "send frag 1 failed");
    CHECK(ws_test_send_masked_frame(fds[0], true, false, 0x00u, ping_comp + split, ping_comp_len - split),
          "send frag 2 failed");
    free(ping_comp);

    f_body = NULL;
    CHECK(ws_test_read_frame(fds[0], &f_op, &f_rsv1, &f_body, &f_len) && f_op == 0x01u && !f_rsv1,
          "pong reply must arrive uncompressed (<256B)");
    CHECK(strstr((const char *)f_body, "\"pong\"") != NULL, "fragmented compressed ping did not yield pong");
    free(f_body);

    /* Verify inbound zip bomb triggers WS close 1009 */
    CHECK(ws_test_send_masked_frame(fds[0], true, true, 0x01u, bomb_comp, bomb_comp_len), "send zip bomb failed");
    free(bomb_comp);
    f_body = NULL;
    CHECK(ws_test_read_frame(fds[0], &f_op, &f_rsv1, &f_body, &f_len) && f_op == 0x08u && f_len >= 2u,
          "zip bomb must trigger close frame");
    uint16_t close_code = (uint16_t)(((uint16_t)f_body[0] << 8) | f_body[1]);
    free(f_body);
    CHECK(close_code == 1009u, "zip bomb close code must be 1009");

    close(fds[0]);
    pthread_join(sth, NULL);
    close(fds[1]);

    /* 4. Non-negotiated connection must reject RSV1 with WS close 1002 */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair 2 failed");
    (void)setsockopt(fds[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fds[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    WsServerThreadArg sarg2 = { hub, fds[1], NULL, &stop_flag };
    CHECK(pthread_create(&sth, NULL, ws_server_thread_fn, &sarg2) == 0, "pthread_create ws server 2 failed");
    CHECK(ws_test_read_http_headers(fds[0], hs_resp, sizeof(hs_resp)), "read 101 (no ext) failed");
    CHECK(strstr(hs_resp, "Sec-WebSocket-Extensions") == NULL, "unnegotiated handshake must omit extension header");
    f_body = NULL;
    CHECK(ws_test_read_frame(fds[0], &f_op, &f_rsv1, &f_body, &f_len) && f_op == 0x01u && !f_rsv1,
          "unnegotiated hello must not set RSV1");
    free(f_body);

    const uint8_t rsv1_msg[4] = { '{', '}', ' ', ' ' };
    CHECK(ws_test_send_masked_frame(fds[0], true, true, 0x01u, rsv1_msg, sizeof(rsv1_msg)),
          "send illegal RSV1 frame failed");
    bool saw_close = false;
    for (int tries = 0; tries < 4; tries++) {
        f_body = NULL;
        CHECK(ws_test_read_frame(fds[0], &f_op, &f_rsv1, &f_body, &f_len),
              "unnegotiated RSV1 must trigger close frame");
        if (f_op == 0x01u && !f_rsv1 && f_body && strstr((const char *)f_body, "\"threads\"") != NULL) {
            free(f_body);
            continue;
        }
        CHECK(f_op == 0x08u && f_len >= 2u, "unnegotiated RSV1 must trigger close frame");
        close_code = (uint16_t)(((uint16_t)f_body[0] << 8) | f_body[1]);
        free(f_body);
        saw_close = true;
        break;
    }
    CHECK(saw_close && close_code == 1002u, "unnegotiated RSV1 close code must be 1002");

    close(fds[0]);
    pthread_join(sth, NULL);
    close(fds[1]);
    hub_destroy(hub);
}

/* 11. Hub ActivityGate transitions (startup grace -> dormancy -> wake -> shutdown abort) */
typedef struct ActivityWaitArg {
    Hub *hub;
    int timeout_ms;
    atomic_bool done;
    atomic_bool result;
    uint64_t end_ms;
} ActivityWaitArg;

static void *activity_wait_worker(void *arg) {
    ActivityWaitArg *wa = (ActivityWaitArg *)arg;
    bool res = hub_wait_active(wa->hub, wa->timeout_ms);
    wa->end_ms = monotonic_ms();
    atomic_store_explicit(&wa->result, res, memory_order_release);
    atomic_store_explicit(&wa->done, true, memory_order_release);
    return NULL;
}

static void test_activity_gate(void) {
    /* NULL safety */
    CHECK(hub_is_active(NULL), "NULL hub must be active");
    CHECK(hub_wait_active(NULL, 0), "NULL hub wait_active must return true");
    hub_touch_activity(NULL);

    RelayConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = 8799;
    snprintf(cfg.bind_spec, sizeof(cfg.bind_spec), "127.0.0.1");
    snprintf(cfg.home_dir, sizeof(cfg.home_dir), "%s/relay_test_nohome", test_tmp_root());
    snprintf(cfg.host_name, sizeof(cfg.host_name), "test-activity");
    snprintf(cfg.token, sizeof(cfg.token), "0123456789abcdef0123456789abcdef");

    Hub *hub = hub_create(&cfg);
    CHECK(hub != NULL, "hub_create failed");

    /* Startup starts active during initial grace window */
    CHECK(hub_is_active(hub), "hub must start active during startup grace");
    CHECK(hub_wait_active(hub, 0), "wait_active(0) must return true while active");

    /* Shorten grace to 50ms and verify transition to dormancy */
    hub_set_activity_grace_ms(hub, 50u);
    test_sleep_ms(80u);
    CHECK(!hub_is_active(hub), "hub must enter dormancy after grace window");
    CHECK(!hub_wait_active(hub, 0), "wait_active(0) must return false while dormant");
    CHECK(!hub_wait_active(hub, 15), "wait_active(15) must time out false while dormant");

    /* events_only client attach + ping must NOT break dormancy */
    DummyWsCtx ev_ctx;
    pthread_mutex_init(&ev_ctx.mu, NULL);
    ev_ctx.sent_count = 0;
    ev_ctx.closed = 0;
    Client *ev_client = hub_client_attach(hub, &ev_ctx, dummy_ws_send, dummy_ws_close, true);
    CHECK(ev_client != NULL, "events_only attach failed");
    CHECK(!hub_is_active(hub), "events_only attach must not wake dormant hub");
    const char *ping_msg = "{\"op\":\"ping\"}";
    hub_handle_ws_message(hub, ev_client, ping_msg, strlen(ping_msg));
    CHECK(!hub_is_active(hub), "ping from events_only client must not wake dormant hub");
    hub_client_detach(hub, ev_client);
    pthread_mutex_destroy(&ev_ctx.mu);

    /* Blocking wait_active(-1) wakes immediately on hub_touch_activity */
    ActivityWaitArg touch_arg;
    memset(&touch_arg, 0, sizeof(touch_arg));
    touch_arg.hub = hub;
    touch_arg.timeout_ms = -1;
    atomic_init(&touch_arg.done, false);
    atomic_init(&touch_arg.result, false);

    pthread_t th1;
    CHECK(pthread_create(&th1, NULL, activity_wait_worker, &touch_arg) == 0, "pthread_create waiter 1 failed");
    test_sleep_ms(20u);
    CHECK(!atomic_load_explicit(&touch_arg.done, memory_order_acquire), "waiter woke prematurely while dormant");

    uint64_t t_touch = monotonic_ms();
    hub_touch_activity(hub);
    pthread_join(th1, NULL);
    CHECK(atomic_load_explicit(&touch_arg.result, memory_order_acquire), "waiter must return true after touch");
    CHECK(touch_arg.end_ms >= t_touch && (touch_arg.end_ms - t_touch) < 100u,
          "touch_activity must wake waiter immediately");

    /* Grace expires again after touch */
    test_sleep_ms(80u);
    CHECK(!hub_is_active(hub), "hub must return to dormancy after touch grace expires");

    /* Foreground client keeps hub active past grace, then arms fresh grace on detach */
    DummyWsCtx fg_ctx;
    pthread_mutex_init(&fg_ctx.mu, NULL);
    fg_ctx.sent_count = 0;
    fg_ctx.closed = 0;
    Client *fg_client = hub_client_attach(hub, &fg_ctx, dummy_ws_send, dummy_ws_close, false);
    CHECK(fg_client != NULL, "foreground attach failed");
    CHECK(hub_is_active(hub), "foreground attach must activate hub");
    test_sleep_ms(80u);
    CHECK(hub_is_active(hub), "hub must stay active while foreground client is attached");
    hub_client_detach(hub, fg_client);
    pthread_mutex_destroy(&fg_ctx.mu);
    CHECK(hub_is_active(hub), "hub must stay active during post-detach grace window");
    test_sleep_ms(80u);
    CHECK(!hub_is_active(hub), "hub must become dormant after post-detach grace expires");

    /* Blocking wait_active(-1) aborts immediately on hub_begin_shutdown */
    ActivityWaitArg shut_arg;
    memset(&shut_arg, 0, sizeof(shut_arg));
    shut_arg.hub = hub;
    shut_arg.timeout_ms = -1;
    atomic_init(&shut_arg.done, false);
    atomic_init(&shut_arg.result, true);

    pthread_t th2;
    CHECK(pthread_create(&th2, NULL, activity_wait_worker, &shut_arg) == 0, "pthread_create waiter 2 failed");
    test_sleep_ms(20u);
    CHECK(!atomic_load_explicit(&shut_arg.done, memory_order_acquire), "waiter 2 exited before shutdown");

    uint64_t t_shut = monotonic_ms();
    hub_begin_shutdown(hub);
    pthread_join(th2, NULL);
    CHECK(!atomic_load_explicit(&shut_arg.result, memory_order_acquire),
          "wait_active must return false on shutdown");
    CHECK(shut_arg.end_ms >= t_shut && (shut_arg.end_ms - t_shut) < 100u,
          "begin_shutdown must abort blocked wait_active immediately");
    CHECK(!hub_is_active(hub), "stopping hub must report inactive");
    CHECK(!hub_wait_active(hub, 100), "stopping hub wait_active must return false immediately");

    hub_destroy(hub);
}

/* 12. One-time 6-digit pairing code generation, exchange, single-use, and lockout */
static void test_pair_code_exchange(void) {
    RelayConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = 8798;
    snprintf(cfg.bind_spec, sizeof(cfg.bind_spec), "127.0.0.1");
    snprintf(cfg.home_dir, sizeof(cfg.home_dir), "%s/relay_test_nohome", test_tmp_root());
    snprintf(cfg.host_name, sizeof(cfg.host_name), "pair-host");
    snprintf(cfg.token, sizeof(cfg.token), "0123456789abcdef0123456789abcdef0123456789abcdef");

    Hub *hub = hub_create(&cfg);
    CHECK(hub != NULL, "hub_create failed");

    /* Before generation, no code may exchange */
    CHECK(!hub_exchange_pair_code(hub, "123456"), "exchange must fail before code generated");

    char code1[7];
    uint32_t ttl = 0u;
    CHECK(hub_generate_pair_code(hub, code1, &ttl), "hub_generate_pair_code failed");
    CHECK(strlen(code1) == 6u, "pair code must be 6 digits");
    CHECK(ttl >= 290u && ttl <= 310u, "pair code TTL must be ~300s");
    for (int i = 0; i < 6; i++) {
        CHECK(code1[i] >= '0' && code1[i] <= '9', "pair code must be ASCII digits");
    }

    /* Formatted code with spaces and dashes must exchange cleanly */
    char formatted[16];
    snprintf(formatted, sizeof(formatted), "%.3s-%.3s ", code1, code1 + 3);
    CHECK(hub_exchange_pair_code(hub, formatted), "valid formatted 6-digit code must exchange");

    /* Single-use: second exchange with same code must fail */
    CHECK(!hub_exchange_pair_code(hub, code1), "replayed 6-digit code must fail");

    /* Lockout after 5 failed attempts */
    char code2[7];
    CHECK(hub_generate_pair_code(hub, code2, &ttl), "second pair code generation failed");
    char wrong[7];
    memcpy(wrong, code2, 7u);
    wrong[0] = (code2[0] == '0') ? '1' : '0';
    for (int attempt = 0; attempt < 5; attempt++) {
        CHECK(!hub_exchange_pair_code(hub, wrong), "wrong 6-digit code must fail");
    }
    /* Even the correct code must now be invalidated */
    CHECK(!hub_exchange_pair_code(hub, code2), "code must lock out after 5 wrong attempts");

    hub_destroy(hub);
}

/* 13. GUI coordinate transforms (Retina 2x, Windows 150%, negative monitor, window crop, downscale) */
static void test_gui_transforms(void) {
    /* Retina 2x display downscaled to 1440 */
    FcGuiTransform retina;
    memset(&retina, 0, sizeof(retina));
    snprintf(retina.coord_space_name, sizeof(retina.coord_space_name), "macos_points");
    retina.origin_x = 0.0;
    retina.origin_y = 0.0;
    retina.source_w = 1512.0;
    retina.source_h = 982.0;
    retina.backing_w = 3024u;
    retina.backing_h = 1964u;
    retina.image_w = 1440u;
    retina.image_h = 935u;
    retina.dpi_scale = 2.0;

    double ix = 0.0, iy = 0.0, hx = 0.0, hy = 0.0;
    CHECK(fc_gui_transform_host_to_image(&retina, 756.0, 491.0, &ix, &iy), "retina host->img failed");
    CHECK(fabs(ix - 720.0) < 1e-6 && fabs(iy - 467.5) < 1e-6, "retina center map mismatch");
    CHECK(fc_gui_transform_to_host(&retina, FC_GUI_SPACE_IMAGE, ix, iy, &hx, &hy), "retina img->host failed");
    CHECK(fabs(hx - 756.0) < 1e-6 && fabs(hy - 491.0) < 1e-6, "retina round-trip drift");

    /* Windows 150% DPI + negative secondary monitor left of primary (x=-1920, y=-300) + window crop + downscale */
    FcGuiTransform neg_win;
    memset(&neg_win, 0, sizeof(neg_win));
    snprintf(neg_win.coord_space_name, sizeof(neg_win.coord_space_name), "windows_physical_px");
    neg_win.origin_x = -1920.0;
    neg_win.origin_y = -300.0;
    neg_win.source_w = 1200.0;
    neg_win.source_h = 800.0;
    neg_win.backing_w = 1200u;
    neg_win.backing_h = 800u;
    neg_win.image_w = 600u;
    neg_win.image_h = 400u;
    neg_win.dpi_scale = 1.5;
    neg_win.cropped = true;

    CHECK(fc_gui_transform_to_host(&neg_win, FC_GUI_SPACE_IMAGE, 0.0, 0.0, &hx, &hy), "neg origin failed");
    CHECK(fabs(hx - (-1920.0)) < 1e-6 && fabs(hy - (-300.0)) < 1e-6, "neg origin mismatch");
    CHECK(fc_gui_transform_to_host(&neg_win, FC_GUI_SPACE_IMAGE, 300.0, 200.0, &hx, &hy), "neg center failed");
    CHECK(fabs(hx - (-1320.0)) < 1e-6 && fabs(hy - 100.0) < 1e-6, "neg center mismatch");
    CHECK(fc_gui_transform_host_to_image(&neg_win, hx, hy, &ix, &iy), "neg round-trip failed");
    CHECK(fabs(ix - 300.0) < 1e-6 && fabs(iy - 200.0) < 1e-6, "neg round-trip mismatch");

    /* Normalized coordinates */
    CHECK(fc_gui_transform_to_host(&neg_win, FC_GUI_SPACE_NORM, 0.25, 0.75, &hx, &hy), "norm->host failed");
    CHECK(fabs(hx - (-1620.0)) < 1e-6 && fabs(hy - 300.0) < 1e-6, "norm->host mismatch");

    /* Host pass-through allowed without transform; image/norm must reject NULL/invalid */
    CHECK(fc_gui_transform_to_host(NULL, FC_GUI_SPACE_HOST, -42.5, 99.25, &hx, &hy), "host passthrough failed");
    CHECK(fabs(hx - (-42.5)) < 1e-9 && fabs(hy - 99.25) < 1e-9, "host passthrough mismatch");
    CHECK(!fc_gui_transform_to_host(NULL, FC_GUI_SPACE_IMAGE, 10.0, 10.0, &hx, &hy), "NULL tr must fail for image space");
    CHECK(!fc_gui_transform_to_host(&retina, FC_GUI_SPACE_IMAGE, NAN, 10.0, &hx, &hy), "NaN must fail");
    FcGuiTransform bad_tr = retina;
    bad_tr.source_w = 0.0;
    CHECK(!fc_gui_transform_host_to_image(&bad_tr, 10.0, 10.0, &ix, &iy), "zero source_w must fail");
}

static void make_test_bgra_frame(FcGuiRawFrame *f, uint32_t w, uint32_t h, uint32_t extra_stride,
                                 double ox, double oy, double sw, double sh) {
    memset(f, 0, sizeof(*f));
    f->width = w;
    f->height = h;
    f->stride = w * 4u + extra_stride;
    f->bgra = (uint8_t *)calloc(1u, (size_t)f->stride * (size_t)h);
    snprintf(f->transform.coord_space_name, sizeof(f->transform.coord_space_name), "macos_points");
    f->transform.origin_x = ox;
    f->transform.origin_y = oy;
    f->transform.source_w = sw;
    f->transform.source_h = sh;
    f->transform.backing_w = w;
    f->transform.backing_h = h;
    f->transform.image_w = w;
    f->transform.image_h = h;
    f->transform.dpi_scale = (sw > 0.0) ? ((double)w / sw) : 1.0;

    for (uint32_t y = 0u; y < h; y++) {
        uint8_t *row = f->bgra + (size_t)y * (size_t)f->stride;
        for (uint32_t x = 0u; x < w; x++) {
            uint8_t *p = row + (size_t)x * 4u;
            p[0] = (uint8_t)((x * 255u) / (w > 1u ? (w - 1u) : 1u));
            p[1] = (uint8_t)((y * 255u) / (h > 1u ? (h - 1u) : 1u));
            p[2] = (uint8_t)(((x + y) * 127u) / (w + h > 1u ? (w + h) : 1u));
            p[3] = 255u;
        }
    }
    fc_gui_image_compute_hashes(f);
}

/* 14. GUI image crop/scale, BLAKE2b exact hash, dHash, 16x16 tile diff, and overlay bounds safety */
static void test_gui_image_pipeline(void) {
    /* Retina 2x negative-monitor frame: 320x160 backing pixels = 160x80 host points at (-1920, -100) */
    FcGuiRawFrame src;
    make_test_bgra_frame(&src, 320u, 160u, 0u, -1920.0, -100.0, 160.0, 80.0);
    CHECK(src.bgra != NULL, "alloc src failed");
    CHECK(strlen(src.exact_hash_hex) == 16u && strlen(src.dhash_hex) == 16u, "hash hex lengths bad");

    /* Stride padding must not alter exact hash or dHash */
    FcGuiRawFrame padded;
    make_test_bgra_frame(&padded, 320u, 160u, 32u, -1920.0, -100.0, 160.0, 80.0);
    CHECK(padded.exact_hash == src.exact_hash, "stride padding altered BLAKE2b exact_hash");
    CHECK(padded.dhash == src.dhash, "stride padding altered dHash");
    CHECK(fc_gui_dhash_distance(padded.dhash, src.dhash) == 0u, "identical dHash distance must be 0");
    fc_gui_raw_frame_free(&padded);

    /* 1-pixel flip changes exact_hash while keeping dHash stable (distance <= 2) */
    FcGuiRawFrame flipped;
    make_test_bgra_frame(&flipped, 320u, 160u, 0u, -1920.0, -100.0, 160.0, 80.0);
    flipped.bgra[0] ^= 0xFFu;
    flipped.bgra[1] ^= 0xFFu;
    flipped.bgra[2] ^= 0xFFu;
    fc_gui_image_compute_hashes(&flipped);
    CHECK(flipped.exact_hash != src.exact_hash, "1-pixel flip did not change exact_hash");
    CHECK(fc_gui_dhash_distance(src.dhash, flipped.dhash) <= 2u, "1-pixel flip broke dHash stability");
    fc_gui_raw_frame_free(&flipped);

    /* Horizontally flipped gradient must yield high dHash Hamming distance */
    FcGuiRawFrame inv;
    make_test_bgra_frame(&inv, 320u, 160u, 0u, 0.0, 0.0, 160.0, 80.0);
    for (uint32_t y = 0u; y < inv.height; y++) {
        uint8_t *row = inv.bgra + (size_t)y * (size_t)inv.stride;
        for (uint32_t x = 0u; x < inv.width; x++) {
            uint8_t *p = row + (size_t)x * 4u;
            uint8_t v = (uint8_t)(255u - (x * 255u) / (inv.width - 1u));
            p[0] = v;
            p[1] = v;
            p[2] = v;
        }
    }
    fc_gui_image_compute_hashes(&inv);
    CHECK(fc_gui_dhash_distance(src.dhash, inv.dhash) >= 32u, "inverted gradient dHash distance too small");
    fc_gui_raw_frame_free(&inv);

    /* Crop host region (-1880, -80, 80, 40) -> 160x80 backing -> downscale maxWidth=80 -> 80x40 output */
    FcGuiRawFrame cropped;
    memset(&cropped, 0, sizeof(cropped));
    FcGuiRect reg = {-1880.0, -80.0, 80.0, 40.0};
    CHECK(fc_gui_image_crop_and_scale(&src, true, reg, 80u, 0u, &cropped) == FC_GUI_OK, "crop_and_scale failed");
    CHECK(cropped.width == 80u && cropped.height == 40u, "cropped+scaled dimensions mismatch");
    CHECK(cropped.transform.cropped, "cropped flag not set");
    CHECK(fabs(cropped.transform.origin_x - (-1880.0)) < 1e-6 &&
          fabs(cropped.transform.origin_y - (-80.0)) < 1e-6, "cropped origin mismatch");
    CHECK(fabs(cropped.transform.source_w - 80.0) < 1e-6 &&
          fabs(cropped.transform.source_h - 40.0) < 1e-6, "cropped source size mismatch");
    CHECK(fabs(cropped.transform.dpi_scale - 2.0) < 1e-6, "cropped dpi_scale mismatch");
    double hx = 0.0, hy = 0.0;
    CHECK(fc_gui_transform_to_host(&cropped.transform, FC_GUI_SPACE_IMAGE, 40.0, 20.0, &hx, &hy),
          "cropped transform_to_host failed");
    CHECK(fabs(hx - (-1840.0)) < 1e-6 && fabs(hy - (-60.0)) < 1e-6, "cropped center host coord mismatch");

    /* Out-of-bounds crop must fail cleanly */
    FcGuiRawFrame bad_crop;
    FcGuiRect oob = {5000.0, 5000.0, 100.0, 100.0};
    CHECK(fc_gui_image_crop_and_scale(&src, true, oob, 0u, 0u, &bad_crop) == FC_GUI_ERR_INVALID,
          "out-of-bounds crop must return INVALID");

    /* 16x16 tile diff bbox verification on 64x64 frame (16 tiles total) */
    FcGuiRawFrame prev_f, curr_f;
    make_test_bgra_frame(&prev_f, 64u, 64u, 0u, -1920.0, 0.0, 128.0, 128.0);
    make_test_bgra_frame(&curr_f, 64u, 64u, 0u, -1920.0, 0.0, 128.0, 128.0);

    FcGuiFrameDiff diff0;
    fc_gui_image_diff(&prev_f, &curr_f, &diff0);
    CHECK(diff0.compared && !diff0.changed && diff0.changed_pct == 0.0, "identical diff must be unchanged");

    /* Paint exactly tile (2, 1) -> image pixels [32..48) x [16..32) */
    for (uint32_t y = 16u; y < 32u; y++) {
        uint8_t *row = curr_f.bgra + (size_t)y * (size_t)curr_f.stride;
        for (uint32_t x = 32u; x < 48u; x++) {
            uint8_t *p = row + (size_t)x * 4u;
            p[0] ^= 0xFFu;
            p[1] ^= 0xFFu;
            p[2] ^= 0xFFu;
        }
    }
    fc_gui_image_compute_hashes(&curr_f);
    FcGuiFrameDiff diff1;
    fc_gui_image_diff(&prev_f, &curr_f, &diff1);
    CHECK(diff1.compared && diff1.changed, "single-tile edit must report changed");
    CHECK(fabs(diff1.changed_pct - 6.25) < 1e-6, "1/16 tile changedPct must be 6.25");
    CHECK(fabs(diff1.diff_bbox_image.x - 32.0) < 1e-6 && fabs(diff1.diff_bbox_image.y - 16.0) < 1e-6 &&
          fabs(diff1.diff_bbox_image.w - 16.0) < 1e-6 && fabs(diff1.diff_bbox_image.h - 16.0) < 1e-6,
          "diff_bbox_image mismatch");
    CHECK(fabs(diff1.diff_bbox_host.x - (-1856.0)) < 1e-6 && fabs(diff1.diff_bbox_host.y - 32.0) < 1e-6 &&
          fabs(diff1.diff_bbox_host.w - 32.0) < 1e-6 && fabs(diff1.diff_bbox_host.h - 32.0) < 1e-6,
          "diff_bbox_host mismatch");

    /* Cross-resolution diff safety under ASan */
    FcGuiFrameDiff diff_xres;
    fc_gui_image_diff(&src, &curr_f, &diff_xres);
    CHECK(diff_xres.compared, "cross-resolution diff must run safely");

    /* Overlay compositor bounds-safety stress test (SoM + grid + cursor including edge/OOB/NaN/1e10 spanning nodes) */
    FcGuiAxNode nodes[5];
    memset(nodes, 0, sizeof(nodes));
    nodes[0].som_id = 1u;
    snprintf(nodes[0].ref, sizeof(nodes[0].ref), "e1");
    nodes[0].bounds = (FcGuiRect){-1870.0, -75.0, 30.0, 18.0};
    nodes[0].is_interactive = true;
    nodes[1].som_id = 2u;
    snprintf(nodes[1].ref, sizeof(nodes[1].ref), "e2");
    nodes[1].bounds = (FcGuiRect){-50000.0, -50000.0, 100.0, 100.0}; /* Way offscreen */
    nodes[2].som_id = 3u;
    snprintf(nodes[2].ref, sizeof(nodes[2].ref), "e3");
    nodes[2].bounds = (FcGuiRect){NAN, 10.0, 20.0, 20.0}; /* NaN bounds */
    nodes[3].som_id = 4u;
    snprintf(nodes[3].ref, sizeof(nodes[3].ref), "e4");
    nodes[3].bounds = (FcGuiRect){-1805.0, -45.0, 40.0, 40.0}; /* Clipped at bottom-right edge */
    nodes[4].som_id = 5u;
    snprintf(nodes[4].ref, sizeof(nodes[4].ref), "e5");
    nodes[4].bounds = (FcGuiRect){-1.0e10, -1.0e10, 2.0e10, 2.0e10}; /* Extreme viewport-spanning bounds */

    FcGuiAxTree tree;
    memset(&tree, 0, sizeof(tree));
    tree.nodes = nodes;
    tree.count = 5u;

    uint64_t before_overlay_hash = cropped.exact_hash;
    FcGuiOverlayOpts ov;
    memset(&ov, 0, sizeof(ov));
    ov.draw_grid = true;
    ov.grid_step = 20u;
    ov.grid_space = FC_GUI_SPACE_HOST;
    ov.draw_som = true;
    ov.draw_cursor = true;
    ov.cursor_valid = true;
    ov.cursor_host_x = -1840.0;
    ov.cursor_host_y = -60.0;
    fc_gui_image_draw_overlays(&cropped, &ov, &tree);
    /* Also verify extreme out-of-range cursor does not trigger float-to-int UB */
    ov.cursor_host_x = 1.0e12;
    ov.cursor_host_y = -1.0e12;
    fc_gui_image_draw_overlays(&cropped, &ov, &tree);
    fc_gui_image_compute_hashes(&cropped);
    CHECK(cropped.exact_hash != before_overlay_hash, "overlays did not draw onto frame");

    /* Tiny 1x1 frame hash + overlay safety */
    FcGuiRawFrame tiny;
    make_test_bgra_frame(&tiny, 1u, 1u, 0u, 0.0, 0.0, 1.0, 1.0);
    fc_gui_image_draw_overlays(&tiny, &ov, &tree);
    fc_gui_raw_frame_free(&tiny);

    fc_gui_raw_frame_free(&prev_f);
    fc_gui_raw_frame_free(&curr_f);
    fc_gui_raw_frame_free(&cropped);
    fc_gui_raw_frame_free(&src);
}

/* 15. Cross-platform key-combo parser */
static void test_gui_key_combo_parser(void) {
    uint16_t kc = 0u;
    uint8_t mods = 0u;

    CHECK(fc_gui_parse_key_combo("primary+shift+p", &kc, &mods), "primary+shift+p failed");
    CHECK(kc == 0x23u && mods == (FC_MOD_PRIMARY | MD_MOD_SHIFT), "primary+shift+p values mismatch");

    CHECK(fc_gui_parse_key_combo("Cmd+Opt+Ctrl+s", &kc, &mods), "Cmd+Opt+Ctrl+s failed");
    CHECK(kc == 0x01u && mods == (MD_MOD_CMD | MD_MOD_OPT | MD_MOD_CTRL), "Cmd+Opt+Ctrl+s mismatch");

    CHECK(fc_gui_parse_key_combo("alt+F4", &kc, &mods), "alt+F4 failed");
    CHECK(kc == 0x76u && mods == MD_MOD_OPT, "alt+F4 mismatch");

    CHECK(fc_gui_parse_key_combo("meta+tab", &kc, &mods), "meta+tab failed");
    CHECK(kc == 0x30u && mods == MD_MOD_CMD, "meta+tab mismatch");

    CHECK(fc_gui_parse_key_combo("enter", &kc, &mods) && kc == 0x24u && mods == 0u, "enter mismatch");
    CHECK(fc_gui_parse_key_combo("return", &kc, &mods) && kc == 0x24u, "return mismatch");
    CHECK(fc_gui_parse_key_combo("escape", &kc, &mods) && kc == 0x35u, "escape mismatch");
    CHECK(fc_gui_parse_key_combo("space", &kc, &mods) && kc == 0x31u, "space mismatch");
    CHECK(fc_gui_parse_key_combo("backspace", &kc, &mods) && kc == 0x33u, "backspace mismatch");
    CHECK(fc_gui_parse_key_combo("delete", &kc, &mods) && kc == 0x75u, "delete mismatch");
    CHECK(fc_gui_parse_key_combo("home", &kc, &mods) && kc == 0x73u, "home mismatch");
    CHECK(fc_gui_parse_key_combo("end", &kc, &mods) && kc == 0x77u, "end mismatch");
    CHECK(fc_gui_parse_key_combo("pageup", &kc, &mods) && kc == 0x74u, "pageup mismatch");
    CHECK(fc_gui_parse_key_combo("pagedown", &kc, &mods) && kc == 0x79u, "pagedown mismatch");
    CHECK(fc_gui_parse_key_combo("up", &kc, &mods) && kc == 0x7Eu, "up mismatch");
    CHECK(fc_gui_parse_key_combo("down", &kc, &mods) && kc == 0x7Du, "down mismatch");
    CHECK(fc_gui_parse_key_combo("left", &kc, &mods) && kc == 0x7Bu, "left mismatch");
    CHECK(fc_gui_parse_key_combo("right", &kc, &mods) && kc == 0x7Cu, "right mismatch");
    CHECK(fc_gui_parse_key_combo("f1", &kc, &mods) && kc == 0x7Au, "f1 mismatch");
    CHECK(fc_gui_parse_key_combo("f12", &kc, &mods) && kc == 0x6Fu, "f12 mismatch");
    CHECK(fc_gui_parse_key_combo("f20", &kc, &mods) && kc == 0x5Au, "f20 mismatch");
    CHECK(fc_gui_parse_key_combo("0", &kc, &mods) && kc == 0x1Du, "0 mismatch");
    CHECK(fc_gui_parse_key_combo("9", &kc, &mods) && kc == 0x19u, "9 mismatch");
    CHECK(fc_gui_parse_key_combo("primary++", &kc, &mods) && kc == 0x18u && mods == FC_MOD_PRIMARY, "primary++ mismatch");
    CHECK(fc_gui_parse_key_combo("shift+/", &kc, &mods) && kc == 0x2Cu && mods == MD_MOD_SHIFT, "shift+/ mismatch");

    /* Invalid combos must be rejected */
    CHECK(!fc_gui_parse_key_combo("", &kc, &mods), "empty combo must fail");
    CHECK(!fc_gui_parse_key_combo("primary", &kc, &mods), "modifier-only must fail");
    CHECK(!fc_gui_parse_key_combo("primary+", &kc, &mods), "trailing plus must fail");
    CHECK(!fc_gui_parse_key_combo("ctrl+notakey", &kc, &mods), "unknown key must fail");
    CHECK(!fc_gui_parse_key_combo("a+b", &kc, &mods), "two non-modifier keys must fail");
}

/* 16. Snapshot LRU eviction, TTL expiry, compact AX formatter, and password redaction */
static void test_gui_snapshots_and_compact_ax(void) {
    FcGuiEngine *eng = fc_gui_engine_create(NULL);
    CHECK(eng != NULL, "fc_gui_engine_create failed");

    char ids[10][FC_GUI_SNAP_ID_CAP];
    FcGuiTransform tr;
    memset(&tr, 0, sizeof(tr));
    tr.source_w = 1000.0;
    tr.source_h = 800.0;
    tr.image_w = 1000u;
    tr.image_h = 800u;

    /* Fill all 8 slots */
    for (int i = 0; i < 8; i++) {
        tr.origin_x = (double)(i * 100);
        CHECK(fc_gui_engine_store_test_snapshot(eng, &tr, NULL, NULL, ids[i]), "store snapshot failed");
        test_sleep_ms(2u);
    }
    /* Touch ids[0] so ids[1] becomes the LRU slot */
    FcGuiTransform out_tr;
    CHECK(fc_gui_engine_lookup_test_snapshot(eng, ids[0], &out_tr) == FC_GUI_OK, "lookup ids[0] failed");
    CHECK(fabs(out_tr.origin_x - 0.0) < 1e-6, "ids[0] transform mismatch");

    /* Storing 9th snapshot must evict ids[1] (LRU) while keeping ids[0] */
    tr.origin_x = 800.0;
    CHECK(fc_gui_engine_store_test_snapshot(eng, &tr, NULL, NULL, ids[8]), "store 9th snapshot failed");
    CHECK(fc_gui_engine_lookup_test_snapshot(eng, ids[1], NULL) == FC_GUI_ERR_SNAPSHOT_EXPIRED,
          "LRU snapshot ids[1] should have been evicted");
    CHECK(fc_gui_engine_lookup_test_snapshot(eng, ids[0], NULL) == FC_GUI_OK,
          "recently touched ids[0] should survive eviction");
    CHECK(fc_gui_engine_lookup_test_snapshot(eng, ids[8], NULL) == FC_GUI_OK,
          "newest ids[8] should be present");

    /* TTL expiry */
    fc_gui_engine_set_snapshot_ttl_ms(eng, 40u);
    CHECK(fc_gui_engine_store_test_snapshot(eng, &tr, NULL, NULL, ids[9]), "store ttl snapshot failed");
    CHECK(fc_gui_engine_lookup_test_snapshot(eng, ids[9], NULL) == FC_GUI_OK, "fresh ttl snap must resolve");
    test_sleep_ms(65u);
    CHECK(fc_gui_engine_lookup_test_snapshot(eng, ids[9], NULL) == FC_GUI_ERR_SNAPSHOT_EXPIRED,
          "expired ttl snap must return SNAPSHOT_EXPIRED");

    fc_gui_engine_destroy(eng);

    /* Compact Playwright-style AX formatter + mandatory password redaction */
    FcGuiAxNode nodes[3];
    memset(nodes, 0, sizeof(nodes));
    snprintf(nodes[0].ref, sizeof(nodes[0].ref), "e1");
    nodes[0].depth = 0u;
    nodes[0].role = FC_ROLE_WINDOW;
    snprintf(nodes[0].name, sizeof(nodes[0].name), "Settings");
    nodes[0].bounds = (FcGuiRect){100.0, 50.0, 800.0, 600.0};
    nodes[0].states = FC_STATE_ENABLED;

    snprintf(nodes[1].ref, sizeof(nodes[1].ref), "e2");
    nodes[1].som_id = 2u;
    nodes[1].depth = 1u;
    nodes[1].role = FC_ROLE_BUTTON;
    snprintf(nodes[1].name, sizeof(nodes[1].name), "Save");
    snprintf(nodes[1].identifier, sizeof(nodes[1].identifier), "btn-save");
    nodes[1].bounds = (FcGuiRect){557.0, 165.0, 52.0, 27.0};
    nodes[1].states = FC_STATE_ENABLED | FC_STATE_DEFAULT;
    nodes[1].is_interactive = true;

    snprintf(nodes[2].ref, sizeof(nodes[2].ref), "e3");
    nodes[2].som_id = 3u;
    nodes[2].depth = 1u;
    nodes[2].role = FC_ROLE_PASSWORD;
    snprintf(nodes[2].name, sizeof(nodes[2].name), "API Secret");
    snprintf(nodes[2].value, sizeof(nodes[2].value), "DO_NOT_LEAK_ME_12345");
    nodes[2].bounds = (FcGuiRect){200.0, 220.0, 240.0, 28.0};
    nodes[2].states = FC_STATE_ENABLED | FC_STATE_FOCUSED | FC_STATE_PASSWORD;
    nodes[2].is_interactive = true;

    FcGuiAxTree tree;
    memset(&tree, 0, sizeof(tree));
    tree.window_id = 4821u;
    snprintf(tree.app_name, sizeof(tree.app_name), "FastControl");
    snprintf(tree.window_title, sizeof(tree.window_title), "Preferences");
    tree.window_bounds = (FcGuiRect){100.0, 50.0, 800.0, 600.0};
    tree.nodes = nodes;
    tree.count = 3u;

    size_t clen = 0u;
    char *compact = fc_gui_ax_format_compact(&tree, &clen);
    CHECK(compact != NULL && clen > 0u, "fc_gui_ax_format_compact failed");
    CHECK(strstr(compact, "  [e2] button \"Save\" #btn-save default (557,165 52x27)") != NULL,
          "compact button line mismatch");
    CHECK(strstr(compact, "value=\"[REDACTED]\"") != NULL, "password field must be redacted");
    CHECK(strstr(compact, "DO_NOT_LEAK_ME_12345") == NULL, "password secret leaked into compact AX text");
    free(compact);

    /* AX normalization must NOT promote containers/focus-only/offscreen/tiny nodes to SoM */
    FcGuiAxNode norm_nodes[5];
    memset(norm_nodes, 0, sizeof(norm_nodes));
    norm_nodes[0].role = FC_ROLE_WINDOW;
    norm_nodes[0].actions = FC_ACT_FOCUS | FC_ACT_SCROLL;
    norm_nodes[0].bounds = (FcGuiRect){0.0, 0.0, 1280.0, 800.0};
    norm_nodes[1].role = FC_ROLE_WEBAREA;
    norm_nodes[1].actions = FC_ACT_FOCUS | FC_ACT_SCROLL;
    norm_nodes[1].bounds = (FcGuiRect){0.0, 60.0, 1280.0, 740.0};
    norm_nodes[2].role = FC_ROLE_BUTTON;
    norm_nodes[2].actions = FC_ACT_PRESS;
    norm_nodes[2].bounds = (FcGuiRect){10.0, 10.0, 80.0, 30.0};
    norm_nodes[3].role = FC_ROLE_BUTTON;
    norm_nodes[3].is_interactive = true;
    norm_nodes[3].states = FC_STATE_OFFSCREEN;
    norm_nodes[3].bounds = (FcGuiRect){10.0, 10.0, 80.0, 30.0};
    norm_nodes[4].role = FC_ROLE_BUTTON;
    norm_nodes[4].is_interactive = true;
    norm_nodes[4].bounds = (FcGuiRect){10.0, 10.0, 2.0, 2.0};
    FcGuiAxTree norm_tree;
    memset(&norm_tree, 0, sizeof(norm_tree));
    norm_tree.nodes = norm_nodes;
    norm_tree.count = 5u;
    fc_gui_test_normalize_ax_tree(&norm_tree);
    CHECK(!norm_nodes[0].is_interactive && norm_nodes[0].som_id == 0u, "window container must not get som_id");
    CHECK(!norm_nodes[1].is_interactive && norm_nodes[1].som_id == 0u, "webarea container must not get som_id");
    CHECK(norm_nodes[2].is_interactive && norm_nodes[2].som_id == 3u && strcmp(norm_nodes[2].ref, "e3") == 0,
          "visible interactive button must get 1:1 som_id matching ref");
    CHECK(norm_nodes[3].som_id == 0u, "offscreen node must not get som_id");
    CHECK(norm_nodes[4].som_id == 0u, "tiny <4x4 node must not get som_id");

    /* Embedded sheet modal sharing parent_window_id must NOT allow clicks outside modal bounds */
    FcGuiModalList mlist;
    memset(&mlist, 0, sizeof(mlist));
    mlist.count = 1u;
    mlist.items[0].window_id = 4821u;
    mlist.items[0].parent_window_id = 4821u;
    mlist.items[0].bounds = (FcGuiRect){300.0, 100.0, 400.0, 200.0};
    CHECK(!fc_gui_test_is_modal_targeted(&mlist, 4821u, true, 50.0, 50.0),
          "click outside embedded sheet bounds must stay modal_blocked");
    CHECK(!fc_gui_test_is_modal_targeted(&mlist, 4821u, false, 0.0, 0.0),
          "pointless action on parent_window_id with sheet must stay modal_blocked");
    CHECK(fc_gui_test_is_modal_targeted(&mlist, 4821u, true, 450.0, 200.0),
          "click inside embedded sheet bounds must be allowed");
    mlist.items[0].window_id = 9999u; /* Separate modal window */
    CHECK(fc_gui_test_is_modal_targeted(&mlist, 9999u, false, 0.0, 0.0),
          "explicit target of distinct modal window_id must be allowed");
}

/* 17. HTTP 304/409 status mapping, ETag matching, CORS expose headers, and live loopback wire check */
static int find_free_tcp_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    int port = -1;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
        socklen_t slen = sizeof(sa);
        if (getsockname(fd, (struct sockaddr *)&sa, &slen) == 0) {
            port = (int)ntohs(sa.sin_port);
        }
    }
    close(fd);
    return port;
}

static bool loopback_http_exchange(int port, const char *req_str, char *out_buf, size_t out_cap) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    struct timeval tv = {2, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons((uint16_t)port);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return false;
    }

    size_t rlen = strlen(req_str);
    size_t sent = 0u;
    while (sent < rlen) {
        ssize_t n = send(fd, req_str + sent, rlen - sent, 0);
        if (n <= 0) {
            close(fd);
            return false;
        }
        sent += (size_t)n;
    }

    size_t got = 0u;
    while (got + 1u < out_cap) {
        ssize_t n = recv(fd, out_buf + got, out_cap - 1u - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    out_buf[got] = '\0';
    close(fd);
    return got > 0u;
}

static void test_gui_http_304_409_and_wire(void) {
    /* Status code mapping and ETag matching */
    CHECK(fc_gui_status_http_code(FC_GUI_ERR_NOT_MODIFIED) == 304, "NOT_MODIFIED must map to 304");
    CHECK(fc_gui_status_http_code(FC_GUI_ERR_SNAPSHOT_EXPIRED) == 409, "SNAPSHOT_EXPIRED must map to 409");
    CHECK(fc_gui_status_http_code(FC_GUI_ERR_STALE_REF) == 409, "STALE_REF must map to 409");
    CHECK(fc_gui_status_http_code(FC_GUI_ERR_MODAL_BLOCKED) == 409, "MODAL_BLOCKED must map to 409");
    CHECK(strcmp(fc_gui_status_code_str(FC_GUI_ERR_MODAL_BLOCKED), "modal_blocked") == 0, "modal_blocked code mismatch");

    CHECK(fc_gui_etag_matches("\"0123456789abcdef\"", "0123456789abcdef"), "quoted ETag match failed");
    CHECK(fc_gui_etag_matches("W/\"0123456789ABCDEF\"", "0123456789abcdef"), "weak case-insensitive ETag match failed");
    CHECK(fc_gui_etag_matches("\"aaaa\", \"0123456789abcdef\"", "0123456789abcdef"), "multi-ETag match failed");
    CHECK(fc_gui_etag_matches("*", "0123456789abcdef"), "wildcard ETag match failed");
    CHECK(!fc_gui_etag_matches("\"deadbeef00000000\"", "0123456789abcdef"), "mismatched ETag must fail");

    /* Live loopback HTTP server verification for /api/gui auth, CORS, 200 status, and 409 Conflict */
    int port = find_free_tcp_port();
    CHECK(port > 0, "find_free_tcp_port failed");

    RelayConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = port;
    snprintf(cfg.bind_spec, sizeof(cfg.bind_spec), "127.0.0.1");
    snprintf(cfg.home_dir, sizeof(cfg.home_dir), "%s/relay_test_nohome", test_tmp_root());
    snprintf(cfg.host_name, sizeof(cfg.host_name), "gui-wire-host");
    snprintf(cfg.token, sizeof(cfg.token), "0123456789abcdef0123456789abcdef");

    Hub *hub = hub_create(&cfg);
    CHECK(hub != NULL, "hub_create failed");
    const char *bind_ips[] = {"127.0.0.1"};
    HttpServer *srv = NULL;
    CHECK(http_server_start(hub, NULL, bind_ips, 1u, port, &srv) == STATUS_OK && srv != NULL,
          "http_server_start failed");

    char wire_resp[4096];

    /* 1. Unauthenticated /api/gui/status must return 401 */
    CHECK(loopback_http_exchange(
              port,
              "GET /api/gui/status HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
              wire_resp, sizeof(wire_resp)),
          "unauth /api/gui/status exchange failed");
    CHECK(strncmp(wire_resp, "HTTP/1.1 401 Unauthorized", 25) == 0, "expected 401 for unauth /api/gui/status");

    /* 2. CORS preflight on /api/gui/screenshot must allow If-None-Match and expose X-FC-* headers */
    CHECK(loopback_http_exchange(
              port,
              "OPTIONS /api/gui/screenshot HTTP/1.1\r\nHost: 127.0.0.1\r\n"
              "Origin: http://localhost:3000\r\nConnection: close\r\n\r\n",
              wire_resp, sizeof(wire_resp)),
          "OPTIONS /api/gui/screenshot failed");
    CHECK(strncmp(wire_resp, "HTTP/1.1 204 No Content", 23) == 0, "expected 204 on OPTIONS");
    CHECK(strstr(wire_resp, "If-None-Match") != NULL, "OPTIONS missing If-None-Match");
    CHECK(strstr(wire_resp, "Access-Control-Expose-Headers:") != NULL &&
          strstr(wire_resp, "X-FC-Snapshot-Id") != NULL,
          "OPTIONS missing Access-Control-Expose-Headers");

    /* 3. Authenticated GET /api/gui/status must return 200 OK with apiVersion:1 */
    CHECK(loopback_http_exchange(
              port,
              "GET /api/gui/status HTTP/1.1\r\nHost: 127.0.0.1\r\n"
              "Authorization: Bearer 0123456789abcdef0123456789abcdef\r\n"
              "Connection: close\r\n\r\n",
              wire_resp, sizeof(wire_resp)),
          "GET /api/gui/status failed");
    CHECK(strncmp(wire_resp, "HTTP/1.1 200 OK", 15) == 0, "expected 200 OK for /api/gui/status");
    CHECK(strstr(wire_resp, "\"apiVersion\":1") != NULL, "/api/gui/status missing apiVersion:1");

    /* 4. Authenticated POST /api/gui/act with expired snapshotId must return HTTP/1.1 409 Conflict */
    const char *act_body = "{\"action\":\"click\",\"snapshotId\":\"snap_99999\",\"ref\":\"e1\"}";
    char act_req[512];
    snprintf(act_req, sizeof(act_req),
             "POST /api/gui/act HTTP/1.1\r\nHost: 127.0.0.1\r\n"
             "Authorization: Bearer 0123456789abcdef0123456789abcdef\r\n"
             "Content-Type: application/json\r\n"
             "Content-Length: %zu\r\n"
             "Connection: close\r\n\r\n%s",
             strlen(act_body), act_body);
    CHECK(loopback_http_exchange(port, act_req, wire_resp, sizeof(wire_resp)),
          "POST /api/gui/act exchange failed");
    CHECK(strncmp(wire_resp, "HTTP/1.1 409 Conflict", 21) == 0,
          "expected HTTP/1.1 409 Conflict status text for expired snapshot");
    CHECK(strstr(wire_resp, "\"code\":\"snapshot_expired\"") != NULL,
          "expected snapshot_expired code in 409 JSON body");

    /* 5. /api/gui/ocr auth (401), method check (405), CORS (204), and stub 503 check */
    CHECK(loopback_http_exchange(
              port,
              "GET /api/gui/ocr HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
              wire_resp, sizeof(wire_resp)),
          "unauth /api/gui/ocr exchange failed");
    CHECK(strncmp(wire_resp, "HTTP/1.1 401 Unauthorized", 25) == 0,
          "expected 401 for unauth /api/gui/ocr");

    CHECK(loopback_http_exchange(
              port,
              "POST /api/gui/ocr HTTP/1.1\r\nHost: 127.0.0.1\r\n"
              "Authorization: Bearer 0123456789abcdef0123456789abcdef\r\n"
              "Content-Length: 0\r\nConnection: close\r\n\r\n",
              wire_resp, sizeof(wire_resp)),
          "POST /api/gui/ocr exchange failed");
    CHECK(strncmp(wire_resp, "HTTP/1.1 405 Method Not Allowed", 31) == 0,
          "expected 405 for POST /api/gui/ocr");

    CHECK(loopback_http_exchange(
              port,
              "OPTIONS /api/gui/ocr HTTP/1.1\r\nHost: 127.0.0.1\r\n"
              "Origin: http://localhost:3000\r\nConnection: close\r\n\r\n",
              wire_resp, sizeof(wire_resp)),
          "OPTIONS /api/gui/ocr exchange failed");
    CHECK(strncmp(wire_resp, "HTTP/1.1 204 No Content", 23) == 0,
          "expected 204 for OPTIONS /api/gui/ocr");

    if (!fc_gui_platform_available()) {
        CHECK(loopback_http_exchange(
                  port,
                  "GET /api/gui/ocr?accurate=1&lang=en-US HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                  "Authorization: Bearer 0123456789abcdef0123456789abcdef\r\n"
                  "Connection: close\r\n\r\n",
                  wire_resp, sizeof(wire_resp)),
              "GET /api/gui/ocr exchange failed");
        CHECK(strncmp(wire_resp, "HTTP/1.1 503 Service Unavailable", 32) == 0,
              "expected 503 on stub /api/gui/ocr");
        CHECK(strstr(wire_resp, "\"code\":\"unsupported\"") != NULL,
              "expected unsupported code in stub /api/gui/ocr");
    }

    http_server_stop(srv);
    http_server_destroy(srv);
    hub_destroy(hub);
}

/* 18. Native OS OCR security guard, fallback threshold, query filter, and AX/OCR text matching */
static void test_gui_ocr_core(void) {
    /* Null-safe free */
    fc_gui_ocr_result_free(NULL);

    /* Fail-closed blocked password/security app guard */
    CHECK(fc_gui_test_is_blocked_ocr_app("SecurityAgent", NULL), "SecurityAgent must be blocked");
    CHECK(fc_gui_test_is_blocked_ocr_app("Keychain Access", NULL), "Keychain Access must be blocked");
    CHECK(fc_gui_test_is_blocked_ocr_app("Passwords", NULL), "Passwords must be blocked");
    CHECK(fc_gui_test_is_blocked_ocr_app("1Password", NULL), "1Password must be blocked");
    CHECK(fc_gui_test_is_blocked_ocr_app("Bitwarden", NULL), "Bitwarden must be blocked");
    CHECK(fc_gui_test_is_blocked_ocr_app("KeePassXC", NULL), "KeePassXC must be blocked");
    CHECK(fc_gui_test_is_blocked_ocr_app("CredentialUIBroker", NULL), "CredentialUIBroker must be blocked");
    CHECK(fc_gui_test_is_blocked_ocr_app("App", "com.apple.Passwords"), "Passwords bundle must be blocked");
    CHECK(fc_gui_test_is_blocked_ocr_app("App", "1password.exe"), "1password.exe must be blocked");
    CHECK(!fc_gui_test_is_blocked_ocr_app("Safari", "com.apple.Safari"), "Safari must not be blocked");
    CHECK(!fc_gui_test_is_blocked_ocr_app("Cursor", "Cursor.exe"), "Cursor must not be blocked");
    CHECK(!fc_gui_test_is_blocked_ocr_app("TextEdit", "com.apple.TextEdit"), "TextEdit must not be blocked");

    /* OCR fallback threshold (<= 3 interactive nodes triggers fallback) */
    FcGuiAxNode fb_nodes[5];
    memset(fb_nodes, 0, sizeof(fb_nodes));
    for (int i = 0; i < 3; i++) fb_nodes[i].is_interactive = true;
    FcGuiAxTree fb_tree;
    memset(&fb_tree, 0, sizeof(fb_tree));
    fb_tree.nodes = fb_nodes;
    fb_tree.count = 5u;

    CHECK(fc_gui_test_should_run_ocr_fallback(NULL, false, true), "NULL tree must trigger ocrFallback");
    CHECK(fc_gui_test_should_run_ocr_fallback(&fb_tree, false, true), "3 interactive nodes must trigger ocrFallback");
    CHECK(!fc_gui_test_should_run_ocr_fallback(&fb_tree, false, false), "disabled ocr flags must not trigger");
    fb_nodes[3].is_interactive = true; /* Now 4 interactive nodes */
    CHECK(!fc_gui_test_should_run_ocr_fallback(&fb_tree, false, true), "4 interactive nodes must not trigger ocrFallback");
    CHECK(fc_gui_test_should_run_ocr_fallback(&fb_tree, true, false), "explicit includeOcr must always run");

    /* AX text matching: prefers exact interactive, skips password and offscreen nodes */
    FcGuiAxNode ax_nodes[4];
    memset(ax_nodes, 0, sizeof(ax_nodes));
    ax_nodes[0].role = FC_ROLE_PASSWORD;
    ax_nodes[0].states = FC_STATE_ENABLED | FC_STATE_PASSWORD;
    ax_nodes[0].is_interactive = true;
    snprintf(ax_nodes[0].name, sizeof(ax_nodes[0].name), "Submit");
    ax_nodes[0].bounds = (FcGuiRect){10.0, 10.0, 100.0, 30.0};

    ax_nodes[1].role = FC_ROLE_TEXT;
    ax_nodes[1].states = FC_STATE_ENABLED;
    ax_nodes[1].is_interactive = false;
    snprintf(ax_nodes[1].name, sizeof(ax_nodes[1].name), "Submit");
    ax_nodes[1].bounds = (FcGuiRect){20.0, 50.0, 80.0, 20.0};

    ax_nodes[2].role = FC_ROLE_BUTTON;
    ax_nodes[2].states = FC_STATE_ENABLED;
    ax_nodes[2].is_interactive = true;
    snprintf(ax_nodes[2].name, sizeof(ax_nodes[2].name), "Submit");
    ax_nodes[2].bounds = (FcGuiRect){400.0, 300.0, 90.0, 32.0};

    ax_nodes[3].role = FC_ROLE_BUTTON;
    ax_nodes[3].states = FC_STATE_ENABLED | FC_STATE_OFFSCREEN;
    ax_nodes[3].is_interactive = true;
    snprintf(ax_nodes[3].name, sizeof(ax_nodes[3].name), "HiddenOnly");
    ax_nodes[3].bounds = (FcGuiRect){500.0, 500.0, 90.0, 32.0};

    FcGuiAxTree ax_tree;
    memset(&ax_tree, 0, sizeof(ax_tree));
    ax_tree.nodes = ax_nodes;
    ax_tree.count = 4u;

    FcGuiRect mbox;
    uint32_t midx = 99u;
    CHECK(fc_gui_test_match_ax_text(&ax_tree, "submit", &mbox, &midx), "AX text match failed");
    CHECK(midx == 2u && fabs(mbox.x - 400.0) < 1e-6, "AX text match must prefer interactive non-password button");
    CHECK(!fc_gui_test_match_ax_text(&ax_tree, "HiddenOnly", &mbox, &midx), "offscreen AX node must not match");

    /* OCR text matching and query filtering */
    FcGuiOcrResult ocr;
    memset(&ocr, 0, sizeof(ocr));
    ocr.lines = (FcGuiOcrLine *)calloc(3u, sizeof(FcGuiOcrLine));
    CHECK(ocr.lines != NULL, "calloc ocr lines failed");
    ocr.count = 3u;
    ocr.capacity = 3u;
    snprintf(ocr.engine, sizeof(ocr.engine), "apple_vision");

    ocr.lines[0].id = 1u;
    snprintf(ocr.lines[0].text, sizeof(ocr.lines[0].text), "Save Draft Now");
    ocr.lines[0].bounds = (FcGuiRect){100.0, 100.0, 140.0, 24.0};
    ocr.lines[0].confidence = 0.99;

    ocr.lines[1].id = 2u;
    snprintf(ocr.lines[1].text, sizeof(ocr.lines[1].text), "Save");
    ocr.lines[1].bounds = (FcGuiRect){500.0, 200.0, 60.0, 28.0};
    ocr.lines[1].confidence = 0.95;

    ocr.lines[2].id = 3u;
    snprintf(ocr.lines[2].text, sizeof(ocr.lines[2].text), "Cancel");
    ocr.lines[2].bounds = (FcGuiRect){600.0, 200.0, 70.0, 28.0};
    ocr.lines[2].confidence = 0.98;

    CHECK(fc_gui_test_match_ocr_text(&ocr, "save", &mbox, &midx), "OCR text match failed");
    CHECK(midx == 1u && fabs(mbox.x - 500.0) < 1e-6, "OCR match must prefer exact match over substring");

    fc_gui_test_filter_ocr_query(&ocr, "SAVE");
    CHECK(ocr.count == 2u, "OCR query filter count mismatch");
    CHECK(strcmp(ocr.lines[0].text, "Save Draft Now") == 0 && strcmp(ocr.lines[1].text, "Save") == 0,
          "OCR query filter ordering mismatch");
    fc_gui_ocr_result_free(&ocr);
    CHECK(ocr.lines == NULL && ocr.count == 0u, "fc_gui_ocr_result_free did not clear struct");
}

extern void agy_test_split_model_effort_slug(
    const char *slug,
    char *out_base,
    size_t base_cap,
    char *out_effort,
    size_t effort_cap
);
extern void agy_test_parse_model_label(
    const char *label,
    const char *raw_model,
    char *out_base_name,
    size_t name_cap,
    char *out_base_slug,
    size_t slug_cap,
    char *out_effort,
    size_t effort_cap
);
extern bool agy_test_resolve_catalog_and_steps(
    const char *catalog_json,
    const char *const *step_jsons,
    const int *step_indices,
    size_t step_count,
    const char *home_dir,
    const char *conv_id,
    const char *pref_model,
    const char *pref_effort,
    bool pref_has_effort,
    char *out_model,
    size_t model_cap,
    char *out_effort,
    size_t effort_cap,
    char *out_send_raw,
    size_t send_raw_cap
);

extern bool agy_test_resolve_outbound(
    const char *catalog_json,
    const char *pref_model,
    const char *pref_effort,
    bool pref_has_effort,
    const char *watch_model,
    const char *watch_effort,
    char *out_raw,
    size_t out_cap
);
extern bool agy_test_tx_neg_cache_retry(
    const char *catalog_json,
    const char *home_dir,
    const char *conv_id,
    int step_idx,
    const char *exec_raw,
    bool expired_neg,
    char *out_model,
    size_t model_cap,
    char *out_effort,
    size_t effort_cap
);

static void test_antigravity_model_resolution(void) {
    char base[128], eff[32], name[128], slug[128], model[128], send_raw[128];

    /* 1. Slug/effort splitting including internal -tiered suffix */
    agy_test_split_model_effort_slug("gemini-helium-tiered-xhigh", base, sizeof(base), eff, sizeof(eff));
    CHECK(strcmp(base, "gemini-helium") == 0 && strcmp(eff, "xhigh") == 0,
          "tiered helium xhigh split mismatch");

    agy_test_split_model_effort_slug("gemini-4-hydrogen-tiered-high", base, sizeof(base), eff, sizeof(eff));
    CHECK(strcmp(base, "gemini-4-hydrogen") == 0 && strcmp(eff, "high") == 0,
          "tiered hydrogen high split mismatch");

    agy_test_split_model_effort_slug("gemini-4-neon-xhigh", base, sizeof(base), eff, sizeof(eff));
    CHECK(strcmp(base, "gemini-4-neon") == 0 && strcmp(eff, "xhigh") == 0,
          "neon xhigh split mismatch");

    agy_test_split_model_effort_slug("gemini-4-neon-tiered", base, sizeof(base), eff, sizeof(eff));
    CHECK(strcmp(base, "gemini-4-neon") == 0 && eff[0] == '\0',
          "tiered without effort split mismatch");

    /* 2. Label parsing */
    agy_test_parse_model_label("Gemini Neon (XHigh)", "MODEL_PLACEHOLDER_M535",
                               name, sizeof(name), slug, sizeof(slug), eff, sizeof(eff));
    CHECK(strcmp(name, "Gemini Neon") == 0 && strcmp(slug, "gemini-4-neon") == 0 &&
          strcmp(eff, "xhigh") == 0,
          "Gemini Neon (XHigh) label parse mismatch");

    agy_test_parse_model_label("Gemini 4 Neon (High)", "MODEL_PLACEHOLDER_M532",
                               name, sizeof(name), slug, sizeof(slug), eff, sizeof(eff));
    CHECK(strcmp(name, "Gemini 4 Neon") == 0 && strcmp(slug, "gemini-4-neon") == 0 &&
          strcmp(eff, "high") == 0,
          "Gemini 4 Neon (High) label parse mismatch");

    static const char *kCatalogJson =
        "{"
        "  \"defaultOverrideModelConfig\": {\"modelOrAlias\": {\"model\": \"MODEL_PLACEHOLDER_M532\"}},"
        "  \"groupedModels\": {"
        "    \"gemini-4-neon\": {\"displayName\": \"Gemini Neon\"},"
        "    \"gemini-helium\": {\"displayName\": \"Gemini Helium\"},"
        "    \"gemini-4-hydrogen\": {\"displayName\": \"Gemini Hydrogen\"},"
        "    \"gemini-4-argon\": {\"displayName\": \"Gemini Argon\"}"
        "  },"
        "  \"clientModelConfigs\": ["
        "    {\"label\": \"Gemini Neon (High)\", \"modelOrAlias\": {\"model\": \"MODEL_PLACEHOLDER_M532\"}},"
        "    {\"label\": \"Gemini Neon (XHigh)\", \"modelOrAlias\": {\"model\": \"MODEL_PLACEHOLDER_M535\"}},"
        "    {\"label\": \"Gemini Helium (XHigh)\", \"modelOrAlias\": {\"model\": \"MODEL_PLACEHOLDER_M559\"}},"
        "    {\"label\": \"Gemini Hydrogen (High)\", \"modelOrAlias\": {\"model\": \"MODEL_PLACEHOLDER_M525\"}},"
        "    {\"label\": \"Gemini Argon (High)\", \"modelOrAlias\": {\"model\": \"MODEL_PLACEHOLDER_M777\"}},"
        "    {\"label\": \"Orchestrator (Carbon)\", \"modelOrAlias\": {\"model\": \"MODEL_PLACEHOLDER_M667\"}}"
        "  ],"
        "  \"deprecatedModelReplacements\": {"
        "    \"gemini-pro-orchestrator-argon\": {"
        "      \"newModelId\": \"gemini-pro-orchestrator\","
        "      \"oldModelEnum\": \"MODEL_PLACEHOLDER_M681\","
        "      \"newModelEnum\": \"MODEL_PLACEHOLDER_M667\""
        "    }"
        "  }"
        "}";

    /* 3. Live bug repro: userInput lastUserConfig.planModel = M535 (Neon XHigh), exec = unlisted M562 */
    {
        const char *steps[] = {
            "{\"type\":\"CORTEX_STEP_TYPE_USER_INPUT\",\"userInput\":{\"lastUserConfig\":{\"plannerConfig\":{\"planModel\":\"MODEL_PLACEHOLDER_M535\"}}}}",
            "{\"type\":\"CORTEX_STEP_TYPE_PLANNER_RESPONSE\",\"metadata\":{\"modelUsage\":{\"model\":\"MODEL_PLACEHOLDER_M562\"},\"generatorModel\":\"MODEL_PLACEHOLDER_M562\"}}"
        };
        const int idxs[] = {487, 520};
        bool matched = agy_test_resolve_catalog_and_steps(
            kCatalogJson, steps, idxs, 2u, NULL, NULL, "", "", false,
            model, sizeof(model), eff, sizeof(eff), send_raw, sizeof(send_raw)
        );
        CHECK(matched, "b83a7068 repro should match outbound catalog variant");
        CHECK(strcmp(model, "gemini-4-neon") == 0, "b83a7068 repro model must resolve to gemini-4-neon");
        CHECK(strcmp(eff, "xhigh") == 0, "b83a7068 repro effort must resolve to xhigh");
        CHECK(strcmp(send_raw, "MODEL_PLACEHOLDER_M535") == 0,
              "b83a7068 repro outbound send must preserve MODEL_PLACEHOLDER_M535");
    }

    /* 4. Unlisted M562 with NO userConfig/lastUserConfig -> resolve via transcript.jsonl + strip -tiered */
    {
        char tmp_home[256];
        char *dir = test_make_tmpdir("fc_agy_tx", tmp_home);
        CHECK(dir != NULL, "test_make_tmpdir failed for antigravity transcript test");
        if (dir) {
            const char *cid = "11111111-2222-3333-4444-555555555555";
            char p1[512], p2[512], p3[512], p4[512], p5[512], p6[512], tfile[512];
            snprintf(p1, sizeof(p1), "%s/.gemini", dir);
            snprintf(p2, sizeof(p2), "%s/antigravity", p1);
            snprintf(p3, sizeof(p3), "%s/brain", p2);
            snprintf(p4, sizeof(p4), "%s/%s", p3, cid);
            snprintf(p5, sizeof(p5), "%s/.system_generated", p4);
            snprintf(p6, sizeof(p6), "%s/logs", p5);
            snprintf(tfile, sizeof(tfile), "%s/transcript.jsonl", p6);
            (void)mkdir(p1, 0700);
            (void)mkdir(p2, 0700);
            (void)mkdir(p3, 0700);
            (void)mkdir(p4, 0700);
            (void)mkdir(p5, 0700);
            (void)mkdir(p6, 0700);
            FILE *fp = fopen(tfile, "wb");
            CHECK(fp != NULL, "fopen transcript.jsonl failed");
            if (fp) {
                fputs("{\"step_index\":1,\"type\":\"PLANNER_RESPONSE\",\"model\":\"gemini-helium-tiered-xhigh\"}\n", fp);
                fputs("{\"step_index\":5,\"type\":\"PLANNER_RESPONSE\",\"model\":\"gemini-4-hydrogen-tiered-high\"}\n", fp);
                fclose(fp);
            }

            const char *steps_h[] = {
                "{\"type\":\"CORTEX_STEP_TYPE_PLANNER_RESPONSE\",\"metadata\":{\"modelUsage\":{\"model\":\"MODEL_PLACEHOLDER_M562\"}}}"
            };
            const int idxs_h[] = {1};
            bool m_h = agy_test_resolve_catalog_and_steps(
                kCatalogJson, steps_h, idxs_h, 1u, dir, cid, "", "", false,
                model, sizeof(model), eff, sizeof(eff), send_raw, sizeof(send_raw)
            );
            CHECK(m_h, "transcript helium fallback should match outbound catalog variant");
            CHECK(strcmp(model, "gemini-helium") == 0 && strcmp(eff, "xhigh") == 0,
                  "transcript helium fallback slug/effort mismatch");
            CHECK(strcmp(send_raw, "MODEL_PLACEHOLDER_M559") == 0,
                  "transcript helium outbound send raw mismatch");

            const char *steps_hy[] = {
                "{\"type\":\"CORTEX_STEP_TYPE_PLANNER_RESPONSE\",\"metadata\":{\"modelUsage\":{\"model\":\"MODEL_PLACEHOLDER_M530\"}}}"
            };
            const int idxs_hy[] = {5};
            bool m_hy = agy_test_resolve_catalog_and_steps(
                kCatalogJson, steps_hy, idxs_hy, 1u, dir, cid, "", "", false,
                model, sizeof(model), eff, sizeof(eff), send_raw, sizeof(send_raw)
            );
            CHECK(m_hy, "transcript hydrogen fallback should match outbound catalog variant");
            CHECK(strcmp(model, "gemini-4-hydrogen") == 0 && strcmp(eff, "high") == 0,
                  "transcript hydrogen fallback slug/effort mismatch");
            CHECK(strcmp(send_raw, "MODEL_PLACEHOLDER_M525") == 0,
                  "transcript hydrogen outbound send raw mismatch");

            /* Negative cache throttles fresh misses (< 2 s) and retries once expired (>= 2 s) */
            bool hit_fresh = agy_test_tx_neg_cache_retry(
                kCatalogJson, dir, cid, 1, "MODEL_PLACEHOLDER_M562", false,
                model, sizeof(model), eff, sizeof(eff)
            );
            CHECK(!hit_fresh && model[0] == '\0',
                  "fresh negative tx cache must throttle repeated disk reads");
            bool hit_expired = agy_test_tx_neg_cache_retry(
                kCatalogJson, dir, cid, 1, "MODEL_PLACEHOLDER_M562", true,
                model, sizeof(model), eff, sizeof(eff)
            );
            CHECK(hit_expired && strcmp(model, "gemini-helium") == 0 && strcmp(eff, "xhigh") == 0,
                  "expired negative tx cache must retry and resolve flushed transcript");

            (void)remove(tfile);
            (void)rmdir(p6);
            (void)rmdir(p5);
            (void)rmdir(p4);
            (void)rmdir(p3);
            (void)rmdir(p2);
            (void)rmdir(p1);
            (void)rmdir(dir);
        }
    }

    /* 5. deprecatedModelReplacements resolves inbound AND upgrades outbound away from old enum */
    {
        const char *steps[] = {
            "{\"type\":\"CORTEX_STEP_TYPE_PLANNER_RESPONSE\",\"metadata\":{\"modelUsage\":{\"model\":\"MODEL_PLACEHOLDER_M681\"}}}"
        };
        const int idxs[] = {3};
        bool matched = agy_test_resolve_catalog_and_steps(
            kCatalogJson, steps, idxs, 1u, NULL, NULL, "", "", false,
            model, sizeof(model), eff, sizeof(eff), send_raw, sizeof(send_raw)
        );
        CHECK(matched, "deprecatedModelReplacements should match canonical outbound variant");
        CHECK(strcmp(model, "gemini-pro-orchestrator") == 0,
              "deprecated enum M681 must map to gemini-pro-orchestrator");
        CHECK(strcmp(send_raw, "MODEL_PLACEHOLDER_M667") == 0,
              "deprecated enum M681 must never be re-emitted outbound (expected M667)");
    }

    /* 6. Newer explicit userConfig.planModel overrides older exec_model */
    {
        const char *steps[] = {
            "{\"type\":\"CORTEX_STEP_TYPE_PLANNER_RESPONSE\",\"metadata\":{\"modelUsage\":{\"model\":\"MODEL_PLACEHOLDER_M535\"}}}",
            "{\"type\":\"CORTEX_STEP_TYPE_USER_INPUT\",\"userInput\":{\"userConfig\":{\"plannerConfig\":{\"planModel\":\"MODEL_PLACEHOLDER_M532\"}}}}"
        };
        const int idxs[] = {10, 11};
        bool matched = agy_test_resolve_catalog_and_steps(
            kCatalogJson, steps, idxs, 2u, NULL, NULL, "", "", false,
            model, sizeof(model), eff, sizeof(eff), send_raw, sizeof(send_raw)
        );
        CHECK(matched && strcmp(model, "gemini-4-neon") == 0 && strcmp(eff, "high") == 0 &&
              strcmp(send_raw, "MODEL_PLACEHOLDER_M532") == 0,
              "newer explicit userConfig.planModel must take precedence");
    }

    /* 7. Dynamic groupedModels lookup works for new non-hardcoded models */
    {
        const char *steps[] = {
            "{\"type\":\"CORTEX_STEP_TYPE_PLANNER_RESPONSE\",\"metadata\":{\"modelUsage\":{\"model\":\"MODEL_PLACEHOLDER_M777\"}}}"
        };
        const int idxs[] = {2};
        bool matched = agy_test_resolve_catalog_and_steps(
            kCatalogJson, steps, idxs, 1u, NULL, NULL, "", "", false,
            model, sizeof(model), eff, sizeof(eff), send_raw, sizeof(send_raw)
        );
        CHECK(matched && strcmp(model, "gemini-4-argon") == 0 && strcmp(eff, "high") == 0 &&
              strcmp(send_raw, "MODEL_PLACEHOLDER_M777") == 0,
              "dynamic groupedModels mapping failed");
    }

    /* 8. Legacy raw placeholder pref is normalized; completely unknown placeholder never leaks */
    {
        bool matched = agy_test_resolve_catalog_and_steps(
            kCatalogJson, NULL, NULL, 0u, NULL, NULL, "MODEL_PLACEHOLDER_M532", "", false,
            model, sizeof(model), eff, sizeof(eff), send_raw, sizeof(send_raw)
        );
        CHECK(matched && strcmp(model, "gemini-4-neon") == 0 && strcmp(eff, "high") == 0 &&
              strcmp(send_raw, "MODEL_PLACEHOLDER_M532") == 0,
              "legacy raw placeholder pref normalization failed");

        const char *steps_unk[] = {
            "{\"type\":\"CORTEX_STEP_TYPE_PLANNER_RESPONSE\",\"metadata\":{\"modelUsage\":{\"model\":\"MODEL_PLACEHOLDER_M999\"}}}"
        };
        const int idxs_unk[] = {1};
        bool m_unk = agy_test_resolve_catalog_and_steps(
            kCatalogJson, steps_unk, idxs_unk, 1u, NULL, NULL, "", "", false,
            model, sizeof(model), eff, sizeof(eff), send_raw, sizeof(send_raw)
        );
        CHECK(!m_unk && model[0] == '\0' && send_raw[0] == '\0',
              "unmapped MODEL_PLACEHOLDER_M999 must never leak raw placeholder");
    }

    /* 9. Stale unlisted M562 pref falls back to watch_model; -tiered & combined slugs resolve outbound; unknown non-enum slugs never leak */
    {
        const char *steps[] = {
            "{\"type\":\"CORTEX_STEP_TYPE_USER_INPUT\",\"userInput\":{\"lastUserConfig\":{\"plannerConfig\":{\"planModel\":\"MODEL_PLACEHOLDER_M535\"}}}}",
            "{\"type\":\"CORTEX_STEP_TYPE_PLANNER_RESPONSE\",\"metadata\":{\"modelUsage\":{\"model\":\"MODEL_PLACEHOLDER_M562\"}}}"
        };
        const int idxs[] = {487, 520};
        bool matched = agy_test_resolve_catalog_and_steps(
            kCatalogJson, steps, idxs, 2u, NULL, NULL, "MODEL_PLACEHOLDER_M562", "", false,
            model, sizeof(model), eff, sizeof(eff), send_raw, sizeof(send_raw)
        );
        CHECK(matched && strcmp(model, "gemini-4-neon") == 0 && strcmp(eff, "xhigh") == 0 &&
              strcmp(send_raw, "MODEL_PLACEHOLDER_M535") == 0,
              "stale M562 pref must fall back to watch_model M535 outbound");

        bool tiered_ok = agy_test_resolve_outbound(
            kCatalogJson, "gemini-helium-tiered-xhigh", "", false, "", "",
            send_raw, sizeof(send_raw)
        );
        CHECK(tiered_ok && strcmp(send_raw, "MODEL_PLACEHOLDER_M559") == 0,
              "tiered helium xhigh pref must resolve outbound to MODEL_PLACEHOLDER_M559");

        bool combined_ok = agy_test_resolve_outbound(
            kCatalogJson, "gemini-4-neon-xhigh", "high", true, "", "",
            send_raw, sizeof(send_raw)
        );
        CHECK(combined_ok && strcmp(send_raw, "MODEL_PLACEHOLDER_M532") == 0,
              "combined neon slug with explicit effort override must resolve to M532");

        bool unknown_slug_ok = agy_test_resolve_outbound(
            kCatalogJson, "unknown-non-enum-slug", "", false, "", "",
            send_raw, sizeof(send_raw)
        );
        CHECK(!unknown_slug_ok && send_raw[0] == '\0',
              "unmapped non-placeholder slug must clear outbound raw_model");

        bool unknown_falls_back = agy_test_resolve_outbound(
            kCatalogJson, "unknown-non-enum-slug", "", false, "gemini-4-neon", "xhigh",
            send_raw, sizeof(send_raw)
        );
        CHECK(unknown_falls_back && strcmp(send_raw, "MODEL_PLACEHOLDER_M535") == 0,
              "unmapped pref slug must fall back to watch_model outbound");
    }
}

extern void http_test_normalize_peer_ip(const struct sockaddr_storage *peer, char out_ip[64]);
extern size_t http_test_active_conns(HttpServer *srv);
extern bool http_test_slot_cap_matrix(void);

static bool loopback_v6_http_exchange(int port, const char *req_str, char *out_buf, size_t out_cap) {
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) return false;
    struct timeval tv = {2, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in6 sa6;
    memset(&sa6, 0, sizeof(sa6));
    sa6.sin6_family = AF_INET6;
    if (inet_pton(AF_INET6, "::1", &sa6.sin6_addr) != 1) {
        close(fd);
        return false;
    }
    sa6.sin6_port = htons((uint16_t)port);
    if (connect(fd, (struct sockaddr *)&sa6, sizeof(sa6)) != 0) {
        close(fd);
        return false;
    }

    size_t rlen = strlen(req_str);
    size_t sent = 0u;
    while (sent < rlen) {
        ssize_t n = send(fd, req_str + sent, rlen - sent, 0);
        if (n <= 0) {
            close(fd);
            return false;
        }
        sent += (size_t)n;
    }

    size_t got = 0u;
    while (got + 1u < out_cap) {
        ssize_t n = recv(fd, out_buf + got, out_cap - 1u - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    out_buf[got] = '\0';
    close(fd);
    return got > 0u;
}

static bool loopback_expect_immediate_resp(int port, char *out_buf, size_t out_cap) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    struct timeval tv = {2, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons((uint16_t)port);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return false;
    }

    size_t got = 0u;
    while (got + 1u < out_cap) {
        ssize_t n = recv(fd, out_buf + got, out_cap - 1u - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    out_buf[got] = '\0';
    close(fd);
    return got > 0u;
}

static void test_http_peer_conn_caps(void) {
    /* 1. Peer IP normalization: IPv4, IPv4-mapped IPv6 (::ffff:a.b.c.d), and pure IPv6 */
    char ip[64];
    {
        struct sockaddr_storage ss;
        memset(&ss, 0, sizeof(ss));
        struct sockaddr_in *s4 = (struct sockaddr_in *)&ss;
        s4->sin_family = AF_INET;
        CHECK(inet_pton(AF_INET, "127.0.0.1", &s4->sin_addr) == 1, "inet_pton v4 loopback failed");
        http_test_normalize_peer_ip(&ss, ip);
        CHECK(strcmp(ip, "127.0.0.1") == 0, "IPv4 loopback normalization mismatch");

        CHECK(inet_pton(AF_INET, "192.168.1.101", &s4->sin_addr) == 1, "inet_pton v4 LAN failed");
        http_test_normalize_peer_ip(&ss, ip);
        CHECK(strcmp(ip, "192.168.1.101") == 0, "IPv4 LAN normalization mismatch");
    }
    {
        struct sockaddr_storage ss;
        memset(&ss, 0, sizeof(ss));
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;
        s6->sin6_family = AF_INET6;
        CHECK(inet_pton(AF_INET6, "::ffff:127.0.0.1", &s6->sin6_addr) == 1,
              "inet_pton v4-mapped loopback failed");
        http_test_normalize_peer_ip(&ss, ip);
        CHECK(strcmp(ip, "127.0.0.1") == 0, "::ffff:127.0.0.1 must normalize to 127.0.0.1");

        CHECK(inet_pton(AF_INET6, "::ffff:10.20.30.40", &s6->sin6_addr) == 1,
              "inet_pton v4-mapped LAN failed");
        http_test_normalize_peer_ip(&ss, ip);
        CHECK(strcmp(ip, "10.20.30.40") == 0, "::ffff:10.20.30.40 must normalize to 10.20.30.40");

        CHECK(inet_pton(AF_INET6, "::1", &s6->sin6_addr) == 1, "inet_pton ::1 failed");
        http_test_normalize_peer_ip(&ss, ip);
        CHECK(strcmp(ip, "::1") == 0, "pure IPv6 ::1 normalization mismatch");

        CHECK(inet_pton(AF_INET6, "2001:db8::1", &s6->sin6_addr) == 1, "inet_pton 2001:db8::1 failed");
        http_test_normalize_peer_ip(&ss, ip);
        CHECK(strcmp(ip, "2001:db8::1") == 0, "pure IPv6 2001:db8::1 normalization mismatch");
    }

    /* 2. Deterministic slot-cap matrix (48 per-peer, 128 global, atomic cleanup) */
    CHECK(http_test_slot_cap_matrix(), "HTTP slot cap matrix (48/peer, 128 global) failed");

    /* 3. Live loopback TCP test: 48 held 127.0.0.1 sockets -> 49th gets 503 while ::1 still gets 401 */
    int port = find_free_tcp_port();
    CHECK(port > 0, "find_free_tcp_port failed for peer cap test");
    if (port <= 0) {
        return;
    }

    RelayConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = port;
    snprintf(cfg.bind_spec, sizeof(cfg.bind_spec), "127.0.0.1,::1");
    snprintf(cfg.home_dir, sizeof(cfg.home_dir), "%s/relay_test_nohome", test_tmp_root());
    snprintf(cfg.host_name, sizeof(cfg.host_name), "peer-cap-host");
    snprintf(cfg.token, sizeof(cfg.token), "0123456789abcdef0123456789abcdef");

    Hub *hub = hub_create(&cfg);
    CHECK(hub != NULL, "hub_create failed for peer cap test");
    if (!hub) {
        return;
    }

    const char *bind_ips[] = {"127.0.0.1", "::1"};
    HttpServer *srv = NULL;
    CHECK(http_server_start(hub, NULL, bind_ips, 2u, port, &srv) == STATUS_OK && srv != NULL,
          "http_server_start failed for peer cap test");
    if (!srv) {
        hub_destroy(hub);
        return;
    }

    int held[48];
    for (size_t i = 0u; i < 48u; i++) {
        held[i] = -1;
    }
    size_t opened = 0u;
    for (size_t i = 0u; i < 48u; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) break;
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = htons((uint16_t)port);
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
            close(fd);
            break;
        }
        /* Send partial HTTP headers so each worker holds its slot inside header read */
        const char *partial = "GET /api/control-panel HTTP/1.1\r\n";
        (void)send(fd, partial, strlen(partial), 0);
        held[opened++] = fd;
    }
    CHECK(opened == 48u, "expected 48 held 127.0.0.1 connections");

    /* Wait deterministically until accept_loop_main has registered all 48 slots */
    for (int tries = 0; tries < 200 && http_test_active_conns(srv) < 48u; tries++) {
        struct timespec ts = {0, 10000000L}; /* 10 ms */
        (void)nanosleep(&ts, NULL);
    }
    CHECK(http_test_active_conns(srv) == 48u, "expected 48 active_conns registered");

    /* 49th connection from 127.0.0.1 must immediately receive HTTP 503 Too Many Clients */
    char wire_resp[1024];
    CHECK(loopback_expect_immediate_resp(port, wire_resp, sizeof(wire_resp)),
          "49th 127.0.0.1 connection did not receive immediate 503");
    CHECK(strncmp(wire_resp, "HTTP/1.1 503 Service Unavailable", 32) == 0,
          "expected HTTP/1.1 503 for 49th connection from same peer IP");
    CHECK(strstr(wire_resp, "Too Many Clients") != NULL,
          "expected Too Many Clients body on 503");

    /* Distinct peer IP (::1) must STILL be accepted (401 Unauthorized, NOT 503) when IPv6 loopback is available */
    char v6_resp[1024];
    if (loopback_v6_http_exchange(
            port,
            "GET /api/control-panel HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
            v6_resp, sizeof(v6_resp))) {
        CHECK(strncmp(v6_resp, "HTTP/1.1 401 Unauthorized", 25) == 0,
              "distinct peer ::1 must be accepted (401) while 127.0.0.1 is capped at 48");
    }

    /* Closing all 48 held sockets releases slots back to 0 and unblocks 127.0.0.1 */
    for (size_t i = 0u; i < opened; i++) {
        if (held[i] >= 0) {
            close(held[i]);
            held[i] = -1;
        }
    }
    for (int tries = 0; tries < 200 && http_test_active_conns(srv) > 0u; tries++) {
        struct timespec ts = {0, 10000000L}; /* 10 ms */
        (void)nanosleep(&ts, NULL);
    }
    CHECK(http_test_active_conns(srv) == 0u, "closing all held sockets must release active_conns to 0");

    CHECK(loopback_http_exchange(
              port,
              "GET /api/control-panel HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
              wire_resp, sizeof(wire_resp)),
          "fresh 127.0.0.1 request after slot release failed");
    CHECK(strncmp(wire_resp, "HTTP/1.1 401 Unauthorized", 25) == 0,
          "127.0.0.1 must succeed (401) after releasing held connections");

    http_server_stop(srv);
    http_server_destroy(srv);
    hub_destroy(hub);
}

/* 21. Android host wire protocol (MD_CTRL_ANDROID_ACTION/STATE, 120 fps ABR, reliable priority, platform HTTP) */
typedef struct RelCapSendCtx {
    uint8_t first_ctrl_kind;
    size_t sent_count;
} RelCapSendCtx;

static MdStatus rel_cap_send_cb(void *ctx,
                                uint8_t msg_type,
                                const MdReliableHeader *hdr,
                                const uint8_t *payload) {
    (void)payload;
    RelCapSendCtx *sc = (RelCapSendCtx *)ctx;
    if (!sc || !hdr) {
        return MD_ERR_PROTOCOL;
    }
    if (msg_type == (uint8_t)MD_MSG_RELIABLE_CTRL) {
        if (sc->sent_count == 0u) {
            sc->first_ctrl_kind = hdr->ctrl_kind;
        }
        sc->sent_count++;
    }
    return MD_OK;
}

static void test_android_host_protocol(void) {
    /* 1. MD_CTRL_ANDROID_ACTION round-trip across all valid actions (1..9) */
    uint8_t buf[16];
    size_t wlen = 0u;
    for (uint8_t id = (uint8_t)MD_ANDROID_ACTION_BACK;
         id <= (uint8_t)MD_ANDROID_ACTION_NOTIFICATIONS;
         ++id) {
        uint8_t arg = (id == (uint8_t)MD_ANDROID_ACTION_SCREEN_OFF) ? MD_ANDROID_SCREEN_TOGGLE : 0u;
        MdAndroidActionCmd in_cmd = { id, arg };
        MdAndroidActionCmd out_cmd = { 0u, 0u };
        CHECK(md_input_encode_android_action(&in_cmd, buf, sizeof(buf), &wlen) == MD_OK,
              "encode android action failed");
        CHECK(wlen == MD_ANDROID_ACTION_WIRE_LEN && buf[0] == id && buf[1] == arg,
              "encoded android action bytes mismatch");
        CHECK(md_input_decode_android_action(buf, wlen, &out_cmd) == MD_OK,
              "decode android action failed");
        CHECK(out_cmd.action_id == id && out_cmd.arg == arg,
              "decoded android action mismatch");
    }

    /* Screen Off explicit arg modes 0 (on), 1 (off), 2 (toggle), reject 3 */
    for (uint8_t mode = 0u; mode <= MD_ANDROID_SCREEN_TOGGLE; ++mode) {
        MdAndroidActionCmd cmd = { (uint8_t)MD_ANDROID_ACTION_SCREEN_OFF, mode };
        MdAndroidActionCmd dec = { 0u, 0u };
        CHECK(md_input_encode_android_action(&cmd, buf, sizeof(buf), &wlen) == MD_OK,
              "screen off mode encode failed");
        CHECK(md_input_decode_android_action(buf, wlen, &dec) == MD_OK && dec.arg == mode,
              "screen off mode decode failed");
    }
    MdAndroidActionCmd bad_screen_arg = { (uint8_t)MD_ANDROID_ACTION_SCREEN_OFF, 3u };
    CHECK(md_input_encode_android_action(&bad_screen_arg, buf, sizeof(buf), &wlen) == MD_ERR_INVALID_ARG,
          "invalid screen off arg must be rejected on encode");
    uint8_t bad_action_wire[2] = { (uint8_t)MD_ANDROID_ACTION_SCREEN_OFF, 3u };
    MdAndroidActionCmd dec_cmd = { 0u, 0u };
    CHECK(md_input_decode_android_action(bad_action_wire, sizeof(bad_action_wire), &dec_cmd) == MD_ERR_PROTOCOL,
          "invalid screen off arg must be rejected on decode");

    /* Invalid action IDs and lengths */
    MdAndroidActionCmd bad_id_lo = { 0u, 0u };
    MdAndroidActionCmd bad_id_hi = { 10u, 0u };
    CHECK(md_input_encode_android_action(&bad_id_lo, buf, sizeof(buf), &wlen) == MD_ERR_INVALID_ARG,
          "action 0 must fail encode");
    CHECK(md_input_encode_android_action(&bad_id_hi, buf, sizeof(buf), &wlen) == MD_ERR_INVALID_ARG,
          "action 10 must fail encode");
    CHECK(md_input_encode_android_action(&(MdAndroidActionCmd){ MD_ANDROID_ACTION_BACK, 0u }, buf, 1u, &wlen) == MD_ERR_BUFFER_TOO_SMALL,
          "tiny action buffer must fail");
    CHECK(md_input_decode_android_action(buf, 1u, &dec_cmd) == MD_ERR_PROTOCOL,
          "short action wire must fail");
    CHECK(md_input_decode_android_action(buf, 3u, &dec_cmd) == MD_ERR_PROTOCOL,
          "long action wire must fail");

    /* 2. MD_CTRL_ANDROID_STATE round-trip, bool normalization, and validation */
    MdAndroidStateMsg st_in = { 1u, MD_ANDROID_CAPTURE_TURBO, 1u, 0xABu };
    MdAndroidStateMsg st_out;
    memset(&st_out, 0, sizeof(st_out));
    CHECK(md_input_encode_android_state(&st_in, buf, sizeof(buf), &wlen) == MD_OK,
          "encode android state failed");
    CHECK(wlen == MD_ANDROID_STATE_WIRE_LEN && buf[0] == 1u && buf[1] == 1u && buf[2] == 1u && buf[3] == 0u,
          "encoded android state bytes mismatch");
    CHECK(md_input_decode_android_state(buf, wlen, &st_out) == MD_OK,
          "decode android state failed");
    CHECK(st_out.screen_off == 1u && st_out.capture_mode == MD_ANDROID_CAPTURE_TURBO &&
          st_out.locked == 1u && st_out.reserved == 0u,
          "decoded android state mismatch");

    MdAndroidStateMsg st_tier2 = { 0u, MD_ANDROID_CAPTURE_TIER2, 0u, 0u };
    CHECK(md_input_encode_android_state(&st_tier2, buf, sizeof(buf), &wlen) == MD_OK,
          "encode tier2 android state failed");
    CHECK(md_input_decode_android_state(buf, wlen, &st_out) == MD_OK &&
          st_out.screen_off == 0u && st_out.capture_mode == MD_ANDROID_CAPTURE_TIER2 && st_out.locked == 0u,
          "decode tier2 android state failed");

    MdAndroidStateMsg bad_mode = { 0u, 3u, 0u, 0u };
    CHECK(md_input_encode_android_state(&bad_mode, buf, sizeof(buf), &wlen) == MD_ERR_INVALID_ARG,
          "invalid capture_mode must fail encode");
    uint8_t bad_state_wire[4] = { 0u, 3u, 0u, 0u };
    CHECK(md_input_decode_android_state(bad_state_wire, sizeof(bad_state_wire), &st_out) == MD_ERR_PROTOCOL,
          "invalid capture_mode must fail decode");
    CHECK(md_input_encode_android_state(&st_tier2, buf, 3u, &wlen) == MD_ERR_BUFFER_TOO_SMALL,
          "tiny state buffer must fail");
    CHECK(md_input_decode_android_state(buf, 3u, &st_out) == MD_ERR_PROTOCOL,
          "short state wire must fail");

    /* 3. 120 FPS portrait stream config round-trip & ABR non-clamping */
    MdStreamConfig sc_in;
    memset(&sc_in, 0, sizeof(sc_in));
    sc_in.target_width = 1080u;
    sc_in.target_height = 2400u;
    sc_in.target_fps = 120u;
    sc_in.max_bitrate_kbps = 24000u;
    sc_in.codec = MD_CODEC_HEVC;
    sc_in.preset = MD_QUALITY_CRISP_TEXT;
    sc_in.hi_dpi = (uint8_t)(MD_STREAM_FLAG_HIDPI | MD_STREAM_FLAG_AUDIO);

    uint8_t sc_wire[32];
    size_t sc_len = 0u;
    MdStreamConfig sc_out;
    memset(&sc_out, 0, sizeof(sc_out));
    CHECK(md_wire_encode_stream_config(&sc_in, sc_wire, sizeof(sc_wire), &sc_len) == MD_OK,
          "encode 120fps stream config failed");
    CHECK(md_wire_decode_stream_config(sc_wire, sc_len, &sc_out) == MD_OK,
          "decode 120fps stream config failed");
    CHECK(sc_out.target_width == 1080u && sc_out.target_height == 2400u &&
          sc_out.target_fps == 120u && sc_out.max_bitrate_kbps == 24000u &&
          sc_out.codec == MD_CODEC_HEVC && sc_out.hi_dpi == (MD_STREAM_FLAG_HIDPI | MD_STREAM_FLAG_AUDIO),
          "120fps stream config values mismatch");

    MdAbrController abr;
    md_abr_init(&abr, MD_PATH_LAN, MD_QUALITY_CRISP_TEXT, 24000u, 120u);
    CHECK(abr.base_fps == 120u && abr.target_fps == 120u,
          "md_abr_init must preserve 120 fps without clamping to 60");

    /* Upgrading 60 -> 120 fps while uncongested must raise target_fps immediately */
    md_abr_init(&abr, MD_PATH_LAN, MD_QUALITY_CRISP_TEXT, 24000u, 60u);
    CHECK(abr.target_fps == 60u, "initial 60 fps expected");
    md_abr_set_stream_config(&abr, &sc_in);
    CHECK(abr.base_fps == 120u && abr.target_fps == 120u,
          "md_abr_set_stream_config must raise target_fps from 60 to 120 immediately when uncongested");

    /* 4. Reliable Tier 2 queue priority for MD_CTRL_ANDROID_ACTION and MD_CTRL_ANDROID_STATE */
    MdReliableChannel rel;
    md_reliable_init(&rel);
    const uint8_t bulk[8] = { 'c', 'l', 'i', 'p', 't', 'e', 'x', 't' };
    for (size_t i = 0u; i < MD_REL_GENERAL_CAP; ++i) {
        CHECK(md_reliable_enqueue(&rel, MD_CTRL_CLIPBOARD_TEXT, bulk, sizeof(bulk)) == MD_OK,
              "bulk clipboard enqueue should succeed up to general cap");
    }
    CHECK(md_reliable_enqueue(&rel, MD_CTRL_CLIPBOARD_TEXT, bulk, sizeof(bulk)) == MD_ERR_BUSY,
          "bulk clipboard enqueue above general cap must return MD_ERR_BUSY");

    uint8_t act_wire[MD_ANDROID_ACTION_WIRE_LEN];
    size_t act_len = 0u;
    MdAndroidActionCmd back_cmd = { (uint8_t)MD_ANDROID_ACTION_BACK, 0u };
    CHECK(md_input_encode_android_action(&back_cmd, act_wire, sizeof(act_wire), &act_len) == MD_OK,
          "encode back cmd failed");
    CHECK(md_reliable_enqueue(&rel, MD_CTRL_ANDROID_ACTION, act_wire, act_len) == MD_OK,
          "MD_CTRL_ANDROID_ACTION must be admitted into Tier 2 when bulk Tier 1 is full");

    uint8_t st_wire[MD_ANDROID_STATE_WIRE_LEN];
    size_t st_len = 0u;
    CHECK(md_input_encode_android_state(&st_in, st_wire, sizeof(st_wire), &st_len) == MD_OK,
          "encode state msg failed");
    CHECK(md_reliable_enqueue(&rel, MD_CTRL_ANDROID_STATE, st_wire, st_len) == MD_OK,
          "MD_CTRL_ANDROID_STATE must be admitted into Tier 2 when bulk Tier 1 is full");

    /* High-priority android action must preempt queued bulk clipboard items on pump */
    RelCapSendCtx sctx;
    memset(&sctx, 0, sizeof(sctx));
    md_reliable_pump(&rel, 1000000ULL, rel_cap_send_cb, &sctx);
    CHECK(sctx.sent_count > 0u && sctx.first_ctrl_kind == (uint8_t)MD_CTRL_ANDROID_ACTION,
          "high-priority MD_CTRL_ANDROID_ACTION must preempt bulk Tier 1 messages");
    md_reliable_destroy(&rel);

    /* 5. Desktop HTTP /pairing and /api/pair/exchange expose platform field */
    int port = find_free_tcp_port();
    CHECK(port > 0, "find_free_tcp_port failed for platform HTTP test");
    if (port <= 0) {
        return;
    }
    RelayConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.port = port;
    snprintf(cfg.bind_spec, sizeof(cfg.bind_spec), "127.0.0.1");
    snprintf(cfg.home_dir, sizeof(cfg.home_dir), "%s/relay_test_nohome", test_tmp_root());
    snprintf(cfg.host_name, sizeof(cfg.host_name), "platform-host");
    snprintf(cfg.token, sizeof(cfg.token), "0123456789abcdef0123456789abcdef0123456789abcdef");

    Hub *hub = hub_create(&cfg);
    CHECK(hub != NULL, "hub_create for platform HTTP test failed");
    if (!hub) {
        return;
    }
    const char *bind_ips[] = {"127.0.0.1"};
    HttpServer *srv = NULL;
    CHECK(http_server_start(hub, NULL, bind_ips, 1u, port, &srv) == STATUS_OK && srv != NULL,
          "http_server_start for platform test failed");
    if (!srv) {
        hub_destroy(hub);
        return;
    }

    char req_buf[512];
    char resp_buf[4096];
    snprintf(req_buf, sizeof(req_buf),
             "GET /pairing HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer %s\r\nConnection: close\r\n\r\n",
             cfg.token);
    CHECK(loopback_http_exchange(port, req_buf, resp_buf, sizeof(resp_buf)), "GET /pairing failed");
    CHECK(strstr(resp_buf, "200 OK") != NULL && strstr(resp_buf, "\"platform\":") != NULL,
          "/pairing must include platform field");

    char pair_code[7];
    uint32_t ttl = 0u;
    CHECK(hub_generate_pair_code(hub, pair_code, &ttl), "generate pair code failed");
    char body_buf[64];
    snprintf(body_buf, sizeof(body_buf), "{\"code\":\"%s\"}", pair_code);
    snprintf(req_buf, sizeof(req_buf),
             "POST /api/pair/exchange HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
             strlen(body_buf), body_buf);
    CHECK(loopback_http_exchange(port, req_buf, resp_buf, sizeof(resp_buf)), "POST /api/pair/exchange failed");
    CHECK(strstr(resp_buf, "200 OK") != NULL && strstr(resp_buf, "\"platform\":") != NULL,
          "/api/pair/exchange must include platform field");

    http_server_stop(srv);
    http_server_destroy(srv);
    hub_destroy(hub);
}

/* 22. Native 0x0 / Retina / 5K / 6K resolution, multi-MB FEC/NACK, and 65 Mbps ABR caps */
typedef struct LargeFecTestCtx {
    MdVideoReassembler *reasm;
    uint32_t drop_shard_a;
    uint32_t drop_shard_b;
    uint32_t total_emitted;
    uint32_t data_emitted;
    uint32_t parity_emitted;
    uint32_t nacks_seen;
    MdVideoNack first_nack;
    MdVideoNack last_nack;
    bool got_frame;
    uint16_t got_w;
    uint16_t got_h;
    size_t got_len;
    const uint8_t *expected_buf;
    bool payload_match;
} LargeFecTestCtx;

static void large_fec_on_frame(void *ctx,
                               const uint8_t *frame_data,
                               size_t frame_len,
                               uint32_t frame_id,
                               uint64_t pts_us,
                               MdVideoCodec codec,
                               uint16_t width,
                               uint16_t height,
                               uint8_t flags) {
    (void)frame_id;
    (void)pts_us;
    (void)codec;
    (void)flags;
    LargeFecTestCtx *c = (LargeFecTestCtx *)ctx;
    c->got_frame = true;
    c->got_w = width;
    c->got_h = height;
    c->got_len = frame_len;
    c->payload_match = (c->expected_buf != NULL && memcmp(frame_data, c->expected_buf, frame_len) == 0);
}

static void large_fec_on_nack(void *ctx, const MdVideoNack *nack) {
    LargeFecTestCtx *c = (LargeFecTestCtx *)ctx;
    if (c->nacks_seen == 0u) {
        c->first_nack = *nack;
    }
    c->nacks_seen += 1u;
    c->last_nack = *nack;
}

static MdStatus large_fec_emit_cb(void *ctx,
                                  const MdVideoShardHeader *hdr,
                                  const uint8_t *payload) {
    LargeFecTestCtx *c = (LargeFecTestCtx *)ctx;
    c->total_emitted += 1u;
    bool is_parity = (hdr->flags & MD_VIDEO_FLAG_PARITY) != 0u;
    if (is_parity) {
        c->parity_emitted += 1u;
    } else {
        c->data_emitted += 1u;
        if (hdr->shard_idx == c->drop_shard_a || hdr->shard_idx == c->drop_shard_b) {
            return MD_OK;
        }
    }
    md_video_reasm_push_shard(c->reasm, hdr, payload, 1000000ULL,
                              large_fec_on_frame, c, large_fec_on_nack, c);
    return MD_OK;
}

static MdStatus large_fec_resend_cb(void *ctx,
                                    const MdVideoShardHeader *hdr,
                                    const uint8_t *payload) {
    LargeFecTestCtx *c = (LargeFecTestCtx *)ctx;
    md_video_reasm_push_shard(c->reasm, hdr, payload, 1020000ULL,
                              large_fec_on_frame, c, large_fec_on_nack, c);
    return MD_OK;
}

typedef struct NativeTrHostProbe {
    pthread_mutex_t mu;
    bool got_cfg;
    MdStreamConfig cfg;
} NativeTrHostProbe;

static void native_tr_host_ctrl_cb(void *ctx,
                                   MdCtrlKind kind,
                                   const uint8_t *payload,
                                   size_t payload_len) {
    NativeTrHostProbe *p = (NativeTrHostProbe *)ctx;
    if (kind == MD_CTRL_STREAM_CONFIG) {
        MdStreamConfig decoded;
        if (md_wire_decode_stream_config(payload, payload_len, &decoded) == MD_OK) {
            pthread_mutex_lock(&p->mu);
            p->cfg = decoded;
            p->got_cfg = true;
            pthread_mutex_unlock(&p->mu);
        }
    }
}

typedef struct NativeTrClientProbe {
    pthread_mutex_t mu;
    bool got_frame;
    uint16_t width;
    uint16_t height;
    size_t len;
} NativeTrClientProbe;

static void native_tr_client_video_cb(void *ctx,
                                      const uint8_t *frame_data,
                                      size_t frame_len,
                                      uint32_t frame_id,
                                      uint64_t pts_us,
                                      MdVideoCodec codec,
                                      uint16_t width,
                                      uint16_t height,
                                      uint8_t flags) {
    (void)frame_data;
    (void)frame_id;
    (void)pts_us;
    (void)codec;
    (void)flags;
    NativeTrClientProbe *p = (NativeTrClientProbe *)ctx;
    pthread_mutex_lock(&p->mu);
    p->got_frame = true;
    p->width = width;
    p->height = height;
    p->len = frame_len;
    pthread_mutex_unlock(&p->mu);
}

static void test_screen_native_res_and_high_bitrate_caps(void) {
    /* 1. Wire round-trip for 0x0 Native, 3456x2234, 5120x2880, 6016x3384, and 65000 kbps */
    const uint16_t test_dims[][2] = {
        { 0u, 0u },
        { 3456u, 2234u },
        { 3840u, 2160u },
        { 5120u, 2880u },
        { 6016u, 3384u }
    };
    for (size_t i = 0u; i < sizeof(test_dims) / sizeof(test_dims[0]); ++i) {
        MdStreamConfig sc_in;
        memset(&sc_in, 0, sizeof(sc_in));
        sc_in.target_width = test_dims[i][0];
        sc_in.target_height = test_dims[i][1];
        sc_in.target_fps = 60u;
        sc_in.max_bitrate_kbps = 65000u;
        sc_in.codec = MD_CODEC_HEVC;
        sc_in.preset = MD_QUALITY_CRISP_TEXT;
        sc_in.hi_dpi = (uint8_t)(MD_STREAM_FLAG_HIDPI | MD_STREAM_FLAG_CHROMA_444);

        uint8_t sc_wire[32];
        size_t sc_len = 0u;
        MdStreamConfig sc_out;
        memset(&sc_out, 0, sizeof(sc_out));
        CHECK(md_wire_encode_stream_config(&sc_in, sc_wire, sizeof(sc_wire), &sc_len) == MD_OK,
              "stream_config encode failed for native/high-res dim");
        CHECK(md_wire_decode_stream_config(sc_wire, sc_len, &sc_out) == MD_OK,
              "stream_config decode failed for native/high-res dim");
        CHECK(sc_out.target_width == test_dims[i][0] &&
              sc_out.target_height == test_dims[i][1] &&
              sc_out.max_bitrate_kbps == 65000u,
              "stream_config must preserve exact native/high-res dims and 65000 kbps");

        MdHandshakeInitPayload hs_in;
        memset(&hs_in, 0, sizeof(hs_in));
        hs_in.handshake_seq = 10u + i;
        hs_in.client_time_us = 123456ULL;
        hs_in.viewport_width = test_dims[i][0];
        hs_in.viewport_height = test_dims[i][1];
        hs_in.target_fps = 60u;
        hs_in.max_bitrate_kbps = 65000u;
        hs_in.codec = (uint8_t)MD_CODEC_HEVC;
        hs_in.preset = (uint8_t)MD_QUALITY_CRISP_TEXT;
        hs_in.path_kind = (uint8_t)MD_PATH_LAN;

        uint8_t hs_wire[256];
        size_t hs_len = 0u;
        MdHandshakeInitPayload hs_out;
        memset(&hs_out, 0, sizeof(hs_out));
        CHECK(md_wire_encode_hs_init_payload(&hs_in, hs_wire, sizeof(hs_wire), &hs_len) == MD_OK,
              "hs_init encode failed for native/high-res dim");
        CHECK(md_wire_decode_hs_init_payload(hs_wire, hs_len, &hs_out) == MD_OK,
              "hs_init decode failed for native/high-res dim");
        CHECK(hs_out.viewport_width == test_dims[i][0] &&
              hs_out.viewport_height == test_dims[i][1] &&
              hs_out.max_bitrate_kbps == 65000u,
              "hs_init must preserve exact native/high-res dims and 65000 kbps");
    }

    /* 2. Large 4.5 MiB 6016x3384 HEVC 4:4:4 IDR keyframe through FEC + NACK retransmit of shard 0 */
    const size_t big_len = 4u * 1024u * 1024u + 512u * 1024u; /* 4.5 MiB > legacy 4 MiB ceiling */
    CHECK(big_len <= MD_MAX_VIDEO_FRAME_LEN, "MD_MAX_VIDEO_FRAME_LEN must hold >= 4.5 MiB 6K IDR");
    uint8_t *big_frame = (uint8_t *)malloc(big_len);
    CHECK(big_frame != NULL, "malloc 4.5 MiB test frame failed");
    if (big_frame) {
        for (size_t i = 0u; i < big_len; ++i) {
            big_frame[i] = (uint8_t)((i * 31u + 17u) & 0xFFu);
        }

        MdFecSender sender;
        MdVideoReassembler reasm;
        CHECK(md_fec_sender_init(&sender) == MD_OK, "md_fec_sender_init for 6K IDR failed");
        CHECK(md_video_reasm_init(&reasm) == MD_OK, "md_video_reasm_init for 6K IDR failed");
        md_fec_sender_set_network(&sender, 0u, 1500u);

        /* Drop two shards from the SAME FEC group (shard 0 and shard P) so 1-parity XOR cannot
         * recover group 0 alone, proving NACK finds shard 0 still intact in the 8192-shard TX ring! */
        size_t expected_d = (big_len + MD_MAX_VIDEO_DATA_SHARD - 1u) / MD_MAX_VIDEO_DATA_SHARD;
        uint32_t expected_p = (uint32_t)((expected_d + 2u) / 3u);
        CHECK(expected_d <= MD_MAX_SHARDS_PER_FRAME && expected_p <= MD_FEC_RX_MAX_PARITY,
              "4.5 MiB keyframe shard/parity counts must fit within raised limits");

        LargeFecTestCtx fctx;
        memset(&fctx, 0, sizeof(fctx));
        fctx.reasm = &reasm;
        fctx.drop_shard_a = 0u;
        fctx.drop_shard_b = expected_p;
        fctx.expected_buf = big_frame;

        CHECK(md_fec_sender_send_frame(&sender, big_frame, big_len, 101u, 500000ULL,
                                       MD_CODEC_HEVC, 6016u, 3384u, MD_VIDEO_FLAG_KEYFRAME,
                                       large_fec_emit_cb, &fctx) == MD_OK,
              "4.5 MiB 6016x3384 IDR send failed");
        CHECK(fctx.data_emitted == expected_d && fctx.parity_emitted == expected_p,
              "4.5 MiB keyframe emitted unexpected shard/parity counts");
        CHECK(!fctx.got_frame && fctx.nacks_seen >= 2u,
              "double drop in group 0 across two windows should emit multi-window selective NACK");
        CHECK(fctx.first_nack.frame_id == 101u && fctx.first_nack.base_shard == 0u &&
              (fctx.first_nack.missing_mask & 1ULL) != 0u,
              "first NACK window must request missing shard 0");
        CHECK(fctx.last_nack.frame_id == 101u && fctx.last_nack.base_shard == expected_p &&
              (fctx.last_nack.missing_mask & 1ULL) != 0u,
              "second NACK window must also request missing shard expected_p in same RTT");

        /* Retransmitting shard 0 via NACK enables FEC group 0 to recover shard P immediately! */
        size_t resent = md_fec_sender_handle_nack(&sender, &fctx.first_nack, large_fec_resend_cb, &fctx);
        CHECK(resent >= 1u, "TX ring must retain shard 0 of a 4.5 MiB keyframe for NACK retransmit");
        CHECK(fctx.got_frame && fctx.got_len == big_len &&
              fctx.got_w == 6016u && fctx.got_h == 3384u && fctx.payload_match,
              "4.5 MiB 6016x3384 IDR must reassemble byte-exact after NACK + FEC recovery");

        /* Also verify a 2.5 MiB 3456x2234 Retina keyframe completes with single drop via 0-RTT FEC */
        const size_t ret_len = 2u * 1024u * 1024u + 512u * 1024u;
        LargeFecTestCtx rctx;
        memset(&rctx, 0, sizeof(rctx));
        rctx.reasm = &reasm;
        rctx.drop_shard_a = 17u;
        rctx.drop_shard_b = 0xFFFFFFFFu;
        rctx.expected_buf = big_frame;
        CHECK(md_fec_sender_send_frame(&sender, big_frame, ret_len, 102u, 600000ULL,
                                       MD_CODEC_HEVC, 3456u, 2234u, MD_VIDEO_FLAG_KEYFRAME,
                                       large_fec_emit_cb, &rctx) == MD_OK,
              "2.5 MiB 3456x2234 IDR send failed");
        CHECK(rctx.got_frame && rctx.got_len == ret_len &&
              rctx.got_w == 3456u && rctx.got_h == 2234u && rctx.payload_match,
              "2.5 MiB 3456x2234 IDR must recover single drop via 0-RTT FEC");

        md_video_reasm_destroy(&reasm);
        md_fec_sender_destroy(&sender);
        free(big_frame);
    }

    /* 3. ABR scaling up to 65000 kbps for MD_QUALITY_CRISP_TEXT (wired + clean Wi-Fi 6E) */
    MdAbrController abr;
    md_abr_init(&abr, MD_PATH_LAN, MD_QUALITY_CRISP_TEXT, 65000u, 60u);
    CHECK(abr.max_kbps == 65000u && abr.target_kbps == 24000u,
          "Crisp Text LAN ABR must start at 24 Mbps with 65 Mbps ceiling");

    uint32_t out_kbps = abr.target_kbps;
    uint32_t out_fps = abr.target_fps;
    uint64_t now_us = 1000000ULL;
    for (int step = 0; step < 14; ++step) {
        now_us += 400000ULL;
        (void)md_abr_on_feedback(&abr, 900u, 0u, now_us, &out_kbps, &out_fps);
    }
    CHECK(abr.target_kbps == 65000u && out_kbps == 65000u && out_fps == 60u,
          "wired LAN Crisp Text ABR must scale smoothly to 65000 kbps");

    /* Clean Wi-Fi 6E (4 ms RTT, 0% loss) must NOT be artificially starved at 22 Mbps */
    md_abr_init(&abr, MD_PATH_LAN, MD_QUALITY_CRISP_TEXT, 0u, 60u);
    CHECK(abr.max_kbps == 65000u, "unset max_bitrate_kbps on LAN Crisp Text must default to 65000");
    now_us = 1000000ULL;
    for (int step = 0; step < 25; ++step) {
        now_us += 400000ULL;
        (void)md_abr_on_feedback(&abr, 4000u, 0u, now_us, &out_kbps, &out_fps);
    }
    CHECK(abr.target_kbps == 65000u,
          "clean 4 ms Wi-Fi 6E LAN Crisp Text ABR must scale to 65000 kbps when zero loss");

    /* Congestion (80 ms RTT spike + 6% loss) must still back off immediately */
    now_us += 500000ULL;
    CHECK(md_abr_on_feedback(&abr, 80000u, 60u, now_us, &out_kbps, &out_fps) &&
          out_kbps < 52000u,
          "ABR must still back off promptly on LAN RTT bloat / loss");

    /* Explicit lower client ceiling (e.g. mobile 20000 kbps) must still be honored strictly */
    MdStreamConfig cap_cfg;
    memset(&cap_cfg, 0, sizeof(cap_cfg));
    cap_cfg.target_fps = 60u;
    cap_cfg.max_bitrate_kbps = 20000u;
    cap_cfg.preset = MD_QUALITY_CRISP_TEXT;
    md_abr_set_stream_config(&abr, &cap_cfg);
    CHECK(abr.max_kbps == 20000u && abr.target_kbps <= 20000u,
          "ABR must honor explicit lower client max_bitrate_kbps ceiling");

    /* 4. Live loopback MdTransport preserves 0x0 Native in handshake and delivers 5120x2880 video */
    MdIdentity host_id, client_id;
    CHECK(md_identity_generate(&host_id) == MD_OK && md_identity_generate(&client_id) == MD_OK,
          "identity generate for native transport test failed");
    MdDeviceStore store;
    md_device_store_init(&store, NULL);

    NativeTrHostProbe hprobe;
    memset(&hprobe, 0, sizeof(hprobe));
    pthread_mutex_init(&hprobe.mu, NULL);

    MdHostTransportConfig hcfg;
    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.listen_port = 0u;
    hcfg.host_identity = &host_id;
    hcfg.device_store = &store;
    snprintf(hcfg.host_name, sizeof(hcfg.host_name), "NativeHost");
    hcfg.callbacks.user_ctx = &hprobe;
    hcfg.callbacks.on_ctrl_msg = native_tr_host_ctrl_cb;

    MdTransport *host_tr = NULL;
    CHECK(md_transport_host_create(&hcfg, &host_tr) == MD_OK && host_tr != NULL,
          "host transport create failed");
    CHECK(md_transport_host_start(host_tr) == MD_OK, "host transport start failed");
    uint16_t udp_port = md_transport_get_bound_port(host_tr);
    uint64_t seq_floor = 0u;
    CHECK(md_transport_host_register_device(host_tr, client_id.x25519_pk, client_id.ed25519_pk,
                                            "NativeClient", &seq_floor) == MD_OK,
          "register native test device failed");

    NativeTrClientProbe cprobe;
    memset(&cprobe, 0, sizeof(cprobe));
    pthread_mutex_init(&cprobe.mu, NULL);

    MdClientTransportConfig ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.client_identity = &client_id;
    memcpy(ccfg.host_x25519_pk, host_id.x25519_pk, MD_KEY_LEN);
    snprintf(ccfg.device_name, sizeof(ccfg.device_name), "NativeClient");
    ccfg.path_count = 1u;
    snprintf(ccfg.paths[0].host, sizeof(ccfg.paths[0].host), "127.0.0.1");
    ccfg.paths[0].port = udp_port;
    ccfg.paths[0].kind = MD_PATH_LAN;
    ccfg.initial_stream.target_width = 0u;
    ccfg.initial_stream.target_height = 0u;
    ccfg.initial_stream.target_fps = 60u;
    ccfg.initial_stream.max_bitrate_kbps = 65000u;
    ccfg.initial_stream.codec = MD_CODEC_HEVC;
    ccfg.initial_stream.preset = MD_QUALITY_CRISP_TEXT;
    ccfg.initial_stream.hi_dpi = (uint8_t)(MD_STREAM_FLAG_HIDPI | MD_STREAM_FLAG_CHROMA_444);
    ccfg.initial_handshake_seq = seq_floor + 1u;
    ccfg.callbacks.user_ctx = &cprobe;
    ccfg.callbacks.on_video_frame = native_tr_client_video_cb;

    MdTransport *cl_tr = NULL;
    CHECK(md_transport_client_create(&ccfg, &cl_tr) == MD_OK && cl_tr != NULL,
          "client transport create failed");
    CHECK(md_transport_client_connect(cl_tr) == MD_OK, "client native connect failed");

    bool host_got_native = false;
    for (int w = 0; w < 50; ++w) {
        pthread_mutex_lock(&hprobe.mu);
        host_got_native = hprobe.got_cfg;
        pthread_mutex_unlock(&hprobe.mu);
        if (host_got_native) break;
        struct timespec ts = { 0, 10000000L };
        (void)nanosleep(&ts, NULL);
    }
    pthread_mutex_lock(&hprobe.mu);
    CHECK(host_got_native && hprobe.cfg.target_width == 0u && hprobe.cfg.target_height == 0u &&
          hprobe.cfg.max_bitrate_kbps == 65000u,
          "md_transport handshake must preserve 0x0 Native and 65000 kbps end-to-end");
    pthread_mutex_unlock(&hprobe.mu);

    uint8_t frame_5k[4096];
    memset(frame_5k, 0x5Au, sizeof(frame_5k));
    CHECK(md_transport_host_send_video(host_tr, frame_5k, sizeof(frame_5k), 1u, 1000ULL,
                                       MD_CODEC_HEVC, 5120u, 2880u, MD_VIDEO_FLAG_KEYFRAME) == MD_OK,
          "host send 5120x2880 keyframe failed");

    bool client_got_5k = false;
    for (int w = 0; w < 50; ++w) {
        pthread_mutex_lock(&cprobe.mu);
        client_got_5k = cprobe.got_frame;
        pthread_mutex_unlock(&cprobe.mu);
        if (client_got_5k) break;
        struct timespec ts = { 0, 10000000L };
        (void)nanosleep(&ts, NULL);
    }
    pthread_mutex_lock(&cprobe.mu);
    CHECK(client_got_5k && cprobe.width == 5120u && cprobe.height == 2880u &&
          cprobe.len == sizeof(frame_5k),
          "client must receive 5120x2880 frame dimensions intact");
    pthread_mutex_unlock(&cprobe.mu);

    md_transport_stop(cl_tr);
    md_transport_destroy(cl_tr);
    md_transport_stop(host_tr);
    md_transport_destroy(host_tr);
    pthread_mutex_destroy(&cprobe.mu);
    pthread_mutex_destroy(&hprobe.mu);
}

/* 23. Multi-window NACK (>128 missing shards in 1 RTT), head-of-line expiry flush + IDR retry, ABR anti-sawtooth */
typedef struct PerfNackCollect {
    MdVideoNack nacks[16];
    size_t count;
    size_t idr_count;
} PerfNackCollect;

static void perf_collect_nack(void *ctx, const MdVideoNack *nack) {
    PerfNackCollect *c = (PerfNackCollect *)ctx;
    if (c->count < 16u) {
        c->nacks[c->count] = *nack;
    }
    c->count += 1u;
    if ((nack->flags & MD_NACK_FLAG_FORCE_IDR) != 0u) {
        c->idr_count += 1u;
    }
}

typedef struct PerfFrameCollect {
    uint32_t frame_ids[8];
    uint8_t flags[8];
    size_t count;
} PerfFrameCollect;

static void perf_collect_frame(void *ctx,
                               const uint8_t *frame_data,
                               size_t frame_len,
                               uint32_t frame_id,
                               uint64_t pts_us,
                               MdVideoCodec codec,
                               uint16_t width,
                               uint16_t height,
                               uint8_t flags) {
    (void)frame_data;
    (void)frame_len;
    (void)pts_us;
    (void)codec;
    (void)width;
    (void)height;
    PerfFrameCollect *f = (PerfFrameCollect *)ctx;
    if (f->count < 8u) {
        f->frame_ids[f->count] = frame_id;
        f->flags[f->count] = flags;
    }
    f->count += 1u;
}

static void test_screen_perf_nack_flush_idr_and_abr_hysteresis(void) {
    /* 1. Multi-window NACK covers > 128 missing shards in a SINGLE tick/RTT */
    MdVideoReassembler reasm;
    CHECK(md_video_reasm_init(&reasm) == MD_OK, "md_video_reasm_init for multi-window NACK failed");
    md_video_reasm_set_rtt_us(&reasm, 5000u);

    uint8_t payload[64];
    memset(payload, 0x33, sizeof(payload));
    MdVideoShardHeader shdr;
    memset(&shdr, 0, sizeof(shdr));
    shdr.frame_id = 50u;
    shdr.pts_us = 1000000ULL;
    shdr.width = 3456u;
    shdr.height = 2234u;
    shdr.data_shards = 300u;
    shdr.parity_shards = 0u;
    shdr.payload_len = (uint16_t)sizeof(payload);
    shdr.codec = (uint8_t)MD_CODEC_HEVC;
    shdr.flags = MD_VIDEO_FLAG_KEYFRAME;

    PerfNackCollect nc;
    PerfFrameCollect fc;
    memset(&nc, 0, sizeof(nc));
    memset(&fc, 0, sizeof(fc));

    /* Deliver only shard 0 -> shards 1..299 (299 shards > 128) are missing! */
    shdr.shard_idx = 0u;
    md_video_reasm_push_shard(&reasm, &shdr, payload, 1000000ULL,
                              perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(nc.count == 0u, "single shard 0 must not prematurely NACK in-flight shards");

    /* At +20 ms (> 12 ms init wait): single tick must emit 5 non-overlapping 64-shard windows
     * covering all 299 missing shards (1..299) in ONE RTT! */
    md_video_reasm_tick_ex(&reasm, 1020000ULL, perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(nc.count == 5u && nc.idr_count == 0u,
          "multi-window NACK must emit 5 windows covering 299 missing shards in 1 RTT");
    size_t bits_requested = 0u;
    for (size_t i = 0u; i < nc.count && i < 16u; ++i) {
        if (i > 0u) {
            CHECK(nc.nacks[i].base_shard >= nc.nacks[i - 1u].base_shard + 64u,
                  "multi-window NACK base_shards must be non-overlapping");
        }
        uint64_t m = nc.nacks[i].missing_mask;
        while (m != 0u) {
            bits_requested += (size_t)(m & 1ULL);
            m >>= 1u;
        }
    }
    CHECK(bits_requested == 299u, "multi-window NACK must request all 299 missing shards in 1 RTT");

    /* 2. Head-of-line expiry flushes completed newer Frame N+1 AND retries FORCE_IDR until IDR arrives */
    md_video_reasm_reset(&reasm);
    md_video_reasm_set_rtt_us(&reasm, 5000u);
    memset(&nc, 0, sizeof(nc));
    memset(&fc, 0, sizeof(fc));

    /* Frame 60 (P-frame, incomplete: only shard 0 of 4 arrives) */
    shdr.frame_id = 60u;
    shdr.data_shards = 4u;
    shdr.flags = 0u;
    shdr.shard_idx = 0u;
    md_video_reasm_push_shard(&reasm, &shdr, payload, 2000000ULL,
                              perf_collect_frame, &fc, perf_collect_nack, &nc);

    /* Frame 61 (P-frame, COMPLETE: 1 of 1 shard arrives, waiting head-of-line behind Frame 60) */
    shdr.frame_id = 61u;
    shdr.data_shards = 1u;
    shdr.flags = 0u;
    shdr.shard_idx = 0u;
    md_video_reasm_push_shard(&reasm, &shdr, payload, 2005000ULL,
                              perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(fc.count == 0u, "completed frame 61 must wait head-of-line while frame 60 is active");

    /* At t=2,250,000 us (> 240 ms deadline): tick expires frame 60, IMMEDIATELY flushes frame 61,
     * and sets pending_idr_recovery with IDR #1. */
    md_video_reasm_tick_ex(&reasm, 2250000ULL, perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(fc.count == 1u && fc.frame_ids[0] == 61u,
          "md_video_reasm_tick_ex must immediately flush completed frame 61 when frame 60 expires");
    CHECK(nc.idr_count == 1u && reasm.pending_idr_recovery,
          "expired frame must trigger IDR #1 and latch pending_idr_recovery");

    /* Simulate lost UDP FORCE_IDR packet on a static screen (zero new shards arrive):
     * after idr_cooldown_us (300 ms), tick MUST retry FORCE_IDR automatically! */
    md_video_reasm_tick_ex(&reasm, 2400000ULL, perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(nc.idr_count == 1u, "IDR retry must respect 300 ms cooldown");
    md_video_reasm_tick_ex(&reasm, 2560000ULL, perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(nc.idr_count == 2u && reasm.pending_idr_recovery,
          "pending_idr_recovery must retry FORCE_IDR automatically on static screen");

    /* Deliver completed keyframe 62 -> clears pending_idr_recovery so retries stop! */
    shdr.frame_id = 62u;
    shdr.data_shards = 1u;
    shdr.flags = MD_VIDEO_FLAG_KEYFRAME;
    shdr.shard_idx = 0u;
    md_video_reasm_push_shard(&reasm, &shdr, payload, 2570000ULL,
                              perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(fc.count == 2u && fc.frame_ids[1] == 62u && !reasm.pending_idr_recovery,
          "completed keyframe must clear pending_idr_recovery");
    md_video_reasm_tick_ex(&reasm, 3200000ULL, perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(nc.idr_count == 2u, "no further IDR retries after completed keyframe received");

    md_video_reasm_destroy(&reasm);

    /* 3. ABR congestion ceiling + >= 2 s hold + >= 1.5 s / 12% upward notification hysteresis */
    MdAbrController abr;
    md_abr_init(&abr, MD_PATH_LAN, MD_QUALITY_CRISP_TEXT, 65000u, 60u);
    uint32_t out_kbps = abr.target_kbps;
    uint32_t out_fps = abr.target_fps;
    uint64_t t = 1000000ULL;

    /* Climb on clean 4 ms Wi-Fi 6E and verify upward notifications stay sparse (<= 3 in 5 s) */
    uint32_t up_notifies = 0u;
    for (int i = 0; i < 12; ++i) {
        t += 400000ULL;
        if (md_abr_on_feedback(&abr, 4000u, 0u, t, &out_kbps, &out_fps)) {
            ++up_notifies;
        }
    }
    CHECK(up_notifies <= 4u && abr.target_kbps >= 40000u,
          "ABR upward notifications must be rate-limited (no 15-reconfig storm)");

    /* Trigger congestion at current bitrate -> immediate downward cut + learned ceiling */
    uint32_t pre_cong = abr.target_kbps;
    t += 400000ULL;
    CHECK(md_abr_on_feedback(&abr, 80000u, 50u, t, &out_kbps, &out_fps) && out_kbps < pre_cong,
          "ABR must apply downward congestion cut immediately");
    uint32_t learned_ceil = abr.congestion_ceiling_kbps;
    uint32_t post_cut = abr.target_kbps;
    CHECK(learned_ceil > 0u && learned_ceil < pre_cong,
          "ABR must learn a congestion ceiling below pre-congestion bitrate");

    /* During the 2.0 s post-congestion hold (4 x 400 ms = 1.6 s), bitrate must NOT bounce up */
    for (int i = 0; i < 4; ++i) {
        t += 400000ULL;
        (void)md_abr_on_feedback(&abr, 4000u, 0u, t, &out_kbps, &out_fps);
    }
    CHECK(abr.target_kbps == post_cut,
          "ABR must hold steady for >= 2.0 s after a congestion cut");

    /* Over the next 6 s of clean link (< 12 s decay window), ABR settles at learned_ceil (no sawtooth!) */
    for (int i = 0; i < 15; ++i) {
        t += 400000ULL;
        (void)md_abr_on_feedback(&abr, 4000u, 0u, t, &out_kbps, &out_fps);
    }
    CHECK(abr.target_kbps <= learned_ceil && abr.target_kbps >= post_cut,
          "ABR must stay bounded by learned congestion ceiling instead of sawtoothing back to 65 Mbps");

    /* After >= 12 s clean link, learned ceiling decays upward so link can recover cleanly */
    for (int i = 0; i < 20; ++i) {
        t += 1000000ULL;
        (void)md_abr_on_feedback(&abr, 4000u, 0u, t, &out_kbps, &out_fps);
    }
    CHECK(abr.target_kbps > learned_ceil,
          "ABR learned congestion ceiling must slowly decay upward after >= 12 s of clean link");
}

/* 24. Wi-Fi ABR resilience, 0-RTT FEC zero-false-loss, upstream frame-gap IDR, adaptive LAN timing, 240 fps */
typedef struct ZeroLossFecCtx {
    MdVideoReassembler *reasm;
    size_t frames_out;
    size_t dropped_injected;
} ZeroLossFecCtx;

static void zero_loss_on_frame(void *ctx,
                               const uint8_t *frame_data,
                               size_t frame_len,
                               uint32_t frame_id,
                               uint64_t pts_us,
                               MdVideoCodec codec,
                               uint16_t width,
                               uint16_t height,
                               uint8_t flags) {
    (void)frame_data;
    (void)frame_len;
    (void)frame_id;
    (void)pts_us;
    (void)codec;
    (void)width;
    (void)height;
    (void)flags;
    ZeroLossFecCtx *z = (ZeroLossFecCtx *)ctx;
    z->frames_out += 1u;
}

static MdStatus zero_loss_emit_cb(void *ctx,
                                  const MdVideoShardHeader *hdr,
                                  const uint8_t *payload) {
    ZeroLossFecCtx *z = (ZeroLossFecCtx *)ctx;
    bool is_parity = (hdr->flags & MD_VIDEO_FLAG_PARITY) != 0u;
    /* Drop 2 data shards in distinct strided FEC groups (both 0-RTT recoverable by XOR parity). */
    if (!is_parity && (hdr->shard_idx == 0u || hdr->shard_idx == 1u)) {
        z->dropped_injected += 1u;
        return MD_OK;
    }
    md_video_reasm_push_shard(z->reasm, hdr, payload, 1000000ULL + (uint64_t)hdr->frame_id * 16000ULL,
                              zero_loss_on_frame, z, NULL, NULL);
    return MD_OK;
}

static void test_screen_wifi_abr_fec_gap_and_240fps(void) {
    /* (a) 0-RTT XOR FEC recovery must NOT inflate loss_permille or cut ABR bitrate */
    MdFecSender sender;
    MdVideoReassembler reasm;
    CHECK(md_fec_sender_init(&sender) == MD_OK, "md_fec_sender_init failed");
    CHECK(md_video_reasm_init(&reasm) == MD_OK, "md_video_reasm_init failed");
    md_fec_sender_set_network(&sender, 0u, 4000u);
    md_video_reasm_set_rtt_us(&reasm, 4000u);

    uint8_t pframe[24 * MD_MAX_VIDEO_DATA_SHARD];
    memset(pframe, 0xA5, sizeof(pframe));
    ZeroLossFecCtx zctx;
    memset(&zctx, 0, sizeof(zctx));
    zctx.reasm = &reasm;

    for (uint32_t fid = 1u; fid <= 3u; ++fid) {
        CHECK(md_fec_sender_send_frame(&sender, pframe, sizeof(pframe), fid,
                                       1000000ULL + (uint64_t)fid * 16667ULL,
                                       MD_CODEC_HEVC, 1080u, 2400u, 0u,
                                       zero_loss_emit_cb, &zctx) == MD_OK,
              "FEC send P-frame failed");
    }
    CHECK(zctx.frames_out == 3u && reasm.fec_recovered_total == 6u && reasm.frames_dropped_total == 0u,
          "all 3 P-frames must recover cleanly in 0-RTT via XOR FEC");
    CHECK(reasm.loss_permille == 0u,
          "0-RTT FEC-recovered shards must NOT count as ABR packet loss");

    MdAbrController abr;
    md_abr_init(&abr, MD_PATH_LAN, MD_QUALITY_CRISP_TEXT, 36000u, 90u);
    uint32_t out_kbps = abr.target_kbps;
    uint32_t out_fps = abr.target_fps;
    uint64_t t = 1000000ULL;
    uint32_t init_kbps = abr.target_kbps;
    /* Feed 0-RTT-recovered loss_permille (0) at 4 ms RTT: bitrate must NEVER cut */
    CHECK(!md_abr_on_feedback(&abr, 4000u, reasm.loss_permille, t, &out_kbps, &out_fps),
          "first clean sample after connect must anchor notify timer without immediate reconfig");
    CHECK(abr.target_kbps >= init_kbps,
          "0-RTT FEC recovery must not cut ABR bitrate");
    /* Verify t+0.7 s does NOT fire a premature upward reconfig (< 1.5 s hysteresis) */
    t += 400000ULL;
    CHECK(!md_abr_on_feedback(&abr, 4000u, 0u, t, &out_kbps, &out_fps),
          "ABR must suppress premature upward reconfig at t+0.4 s");
    t += 350000ULL;
    CHECK(!md_abr_on_feedback(&abr, 4000u, 0u, t, &out_kbps, &out_fps),
          "ABR must suppress premature upward reconfig at t+0.75 s");

    /* (b) Zero-loss Wi-Fi DTIM/coex jitter (65 ms) and app-limited idle traffic (200 kbps)
     * must NOT cut ABR bitrate; active-traffic sustained severe bloat (110 ms, srtt > 75 ms)
     * MUST cut promptly; LAN Crisp Text holds >= 10000 kbps floor under RTT bloat and only
     * drops below on sustained >= 15% unrecovered loss. */
    uint32_t pre_spike_kbps = abr.target_kbps;
    /* Idle / app-limited screen (200 kbps < 25% of 24000 kbps) with repeated 65-120 ms DTIM blips */
    md_abr_set_observed_tx_kbps(&abr, 200u);
    for (int i = 0; i < 4; ++i) {
        t += 200000ULL;
        CHECK(!md_abr_on_feedback(&abr, 65000u, 0u, t, &out_kbps, &out_fps) &&
              abr.target_kbps == pre_spike_kbps,
              "zero-loss 65 ms Wi-Fi DTIM RTT jitter while idle must NOT cut ABR bitrate");
    }
    for (int i = 0; i < 4; ++i) {
        t += 200000ULL;
        CHECK(!md_abr_on_feedback(&abr, 120000u, 0u, t, &out_kbps, &out_fps) &&
              abr.target_kbps == pre_spike_kbps,
              "app-limited idle traffic with 0% loss must ignore RTT-only cuts even at 120 ms");
    }
    /* Return to clean 4 ms idle: app-limited screen at >= 24 Mbps must not churn upward */
    for (int i = 0; i < 5; ++i) {
        t += 400000ULL;
        CHECK(!md_abr_on_feedback(&abr, 4000u, 0u, t, &out_kbps, &out_fps) &&
              abr.target_kbps == pre_spike_kbps,
              "app-limited idle screen at >= 24 Mbps must not fire upward codec reconfigs");
    }

    /* Switch to active scrolling traffic (18000 kbps >= 25% of target_kbps):
     * 65 ms zero-loss Wi-Fi DTIM/coex blips must STILL not cut (< 90 ms zero-loss threshold). */
    md_abr_set_observed_tx_kbps(&abr, 18000u);
    for (int i = 0; i < 4; ++i) {
        t += 200000ULL;
        CHECK(!md_abr_on_feedback(&abr, 65000u, 0u, t, &out_kbps, &out_fps) &&
              abr.target_kbps >= pre_spike_kbps,
              "zero-loss 65 ms Wi-Fi coex RTT jitter during active traffic must NOT cut ABR");
    }
    /* Reset srtt back to 4 ms baseline before testing single spike vs sustained 110 ms bloat */
    for (int i = 0; i < 8; ++i) {
        t += 200000ULL;
        (void)md_abr_on_feedback(&abr, 4000u, 0u, t, &out_kbps, &out_fps);
    }
    uint32_t pre_sustained_kbps = abr.target_kbps;
    /* Single 110 ms spike must NOT cut */
    t += 200000ULL;
    CHECK(!md_abr_on_feedback(&abr, 110000u, 0u, t, &out_kbps, &out_fps) &&
          abr.target_kbps == pre_sustained_kbps,
          "single 110 ms active-traffic RTT spike with 0% loss must NOT cut ABR bitrate");
    /* Normal 6 ms sample clears spike streak */
    t += 200000ULL;
    (void)md_abr_on_feedback(&abr, 6000u, 0u, t, &out_kbps, &out_fps);
    CHECK(abr.rtt_spike_streak == 0u && abr.target_kbps >= pre_sustained_kbps,
          "normal 6 ms sample must clear single-spike streak without bitrate cut");

    /* Active-traffic sustained 110 ms bloat (>= 2 consecutive samples AND srtt > 75 ms) MUST cut */
    pre_sustained_kbps = abr.target_kbps;
    bool sustained_cut = false;
    for (int i = 0; i < 5; ++i) {
        t += 200000ULL;
        if (md_abr_on_feedback(&abr, 110000u, 0u, t, &out_kbps, &out_fps) &&
            out_kbps < pre_sustained_kbps) {
            sustained_cut = true;
            break;
        }
    }
    CHECK(sustained_cut && abr.target_kbps < pre_sustained_kbps,
          "active-traffic sustained 110 ms RTT bloat must cut ABR bitrate promptly");

    /* Repeated active-traffic moderate RTT bloat (120 ms < 150 ms, 0% loss) must hold 10000 kbps floor */
    for (int i = 0; i < 8; ++i) {
        t += 800000ULL;
        (void)md_abr_on_feedback(&abr, 120000u, 0u, t, &out_kbps, &out_fps);
    }
    CHECK(abr.target_kbps == 10000u,
          "LAN Crisp Text must hold 10000 kbps floor under moderate RTT bloat without severe bloat");

    /* Sustained severe active queue bloat (srtt >= 150 ms for >= 2 congested cuts, even 0% loss)
     * must drain cleanly below the 10000 kbps floor within <= 2 s instead of hanging. */
    for (int i = 0; i < 6; ++i) {
        t += 350000ULL;
        (void)md_abr_on_feedback(&abr, 200000u, 0u, t, &out_kbps, &out_fps);
    }
    CHECK(abr.target_kbps < 10000u && abr.target_kbps >= 2500u,
          "sustained active srtt >= 150 ms severe bloat must drain cleanly below 10000 kbps floor");

    /* Reset and verify sustained >= 15% unrecovered loss also allows emergency drop below 10000 kbps */
    md_abr_init(&abr, MD_PATH_LAN, MD_QUALITY_CRISP_TEXT, 36000u, 90u);
    md_abr_set_observed_tx_kbps(&abr, 18000u);
    t = 1000000ULL;
    for (int i = 0; i < 6; ++i) {
        t += 400000ULL;
        (void)md_abr_on_feedback(&abr, 90000u, 180u, t, &out_kbps, &out_fps);
    }
    CHECK(abr.target_kbps < 10000u && abr.target_kbps >= 2500u,
          "sustained >= 15% unrecovered loss must allow emergency drop below 10000 kbps floor");

    /* md_transport_set_host_max_kbps(12000) clamps initial/target bitrate immediately, persists
     * across connect, and md_transport_update_host_perf low measured idle window never clobbers
     * authoritative t_bitrate_kbps telemetry. */
    {
        MdIdentity hid;
        CHECK(md_identity_generate(&hid) == MD_OK, "identity generate for host_max test failed");
        MdDeviceStore hstore;
        md_device_store_init(&hstore, NULL);
        MdHostTransportConfig hcfg;
        memset(&hcfg, 0, sizeof(hcfg));
        hcfg.listen_port = 0u;
        hcfg.host_identity = &hid;
        hcfg.device_store = &hstore;
        snprintf(hcfg.host_name, sizeof(hcfg.host_name), "MaxKbpsHost");
        MdTransport *htr = NULL;
        CHECK(md_transport_host_create(&hcfg, &htr) == MD_OK && htr != NULL,
              "md_transport_host_create failed");
        MdTelemetrySnapshot snap;
        md_transport_get_telemetry(htr, &snap);
        CHECK(snap.bitrate_kbps == 24000u, "initial host telemetry bitrate must start at 24000 kbps");

        md_transport_set_host_max_kbps(htr, 12000u);
        md_transport_get_telemetry(htr, &snap);
        CHECK(snap.bitrate_kbps == 12000u,
              "md_transport_set_host_max_kbps(12000) must clamp initial/target bitrate to 12000 kbps");

        /* Quiet measured idle window (54 kbps) must NEVER overwrite authoritative t_bitrate_kbps */
        md_transport_update_host_perf(htr, 1200u, 10u, 54u, 1080u, 2400u, 0u, 0u);
        md_transport_get_telemetry(htr, &snap);
        CHECK(snap.bitrate_kbps == 12000u,
              "md_transport_update_host_perf low measured idle kbps must NOT clobber t_bitrate_kbps");

        /* Verify running host io_thread also applies live mid-session downward clamp cleanly */
        CHECK(md_transport_host_start(htr) == MD_OK, "md_transport_host_start failed");
        md_transport_set_host_max_kbps(htr, 10000u);
        md_transport_get_telemetry(htr, &snap);
        CHECK(snap.bitrate_kbps == 10000u,
              "live md_transport_set_host_max_kbps(10000) must immediately clamp t_bitrate_kbps");

        md_transport_stop(htr);
        md_transport_destroy(htr);
    }

    /* host_max_kbps caps upward probing cleanly without phantom notifications above ceiling */
    md_abr_init(&abr, MD_PATH_LAN, MD_QUALITY_CRISP_TEXT, 0u, 90u);
    md_abr_set_host_max_kbps(&abr, 36000u);
    CHECK(abr.max_kbps == 36000u, "md_abr_set_host_max_kbps must cap LAN max_kbps");
    t = 1000000ULL;
    uint32_t post_cap_notifies = 0u;
    bool reached_cap = false;
    for (int i = 0; i < 20; ++i) {
        t += 400000ULL;
        bool notified = md_abr_on_feedback(&abr, 4000u, 0u, t, &out_kbps, &out_fps);
        if (reached_cap && notified) {
            post_cap_notifies += 1u;
        }
        if (notified && out_kbps == 36000u) {
            reached_cap = true;
        }
    }
    CHECK(abr.target_kbps == 36000u && reached_cap && post_cap_notifies == 0u,
          "ABR must settle at host_max_kbps with zero phantom notifications afterward");

    /* (c) Upstream frame_id gap on P-frame (5171 -> 5173, zero UDP drops) triggers FORCE_IDR */
    md_video_reasm_reset(&reasm);
    md_video_reasm_set_rtt_us(&reasm, 5000u);
    PerfNackCollect nc;
    PerfFrameCollect fc;
    memset(&nc, 0, sizeof(nc));
    memset(&fc, 0, sizeof(fc));

    uint8_t tiny[32];
    memset(tiny, 0x42, sizeof(tiny));
    MdVideoShardHeader shdr;
    memset(&shdr, 0, sizeof(shdr));
    shdr.width = 1080u;
    shdr.height = 2400u;
    shdr.data_shards = 1u;
    shdr.parity_shards = 0u;
    shdr.shard_idx = 0u;
    shdr.payload_len = (uint16_t)sizeof(tiny);
    shdr.codec = (uint8_t)MD_CODEC_HEVC;

    /* Frame 5170 (IDR) + Frame 5171 (consecutive P-frame): zero IDR requests */
    shdr.frame_id = 5170u;
    shdr.flags = MD_VIDEO_FLAG_KEYFRAME;
    md_video_reasm_push_shard(&reasm, &shdr, tiny, 1000000ULL,
                              perf_collect_frame, &fc, perf_collect_nack, &nc);
    shdr.frame_id = 5171u;
    shdr.flags = 0u;
    md_video_reasm_push_shard(&reasm, &shdr, tiny, 1016000ULL,
                              perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(fc.count == 2u && nc.idr_count == 0u && !reasm.pending_idr_recovery,
          "consecutive frames must not trigger false IDR recovery");

    /* Frame 5172 missing upstream -> Frame 5173 (P-frame) arrives intact: MUST trigger FORCE_IDR! */
    shdr.frame_id = 5173u;
    shdr.flags = 0u;
    md_video_reasm_push_shard(&reasm, &shdr, tiny, 1048000ULL,
                              perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(fc.count == 3u && nc.idr_count == 1u && reasm.pending_idr_recovery &&
          reasm.pending_idr_frame_id == 5172u,
          "upstream frame_id gap on P-frame must immediately trigger FORCE_IDR and pending_idr_recovery");

    /* Lost FORCE_IDR retries automatically after cooldown until a keyframe arrives */
    md_video_reasm_tick_ex(&reasm, 1400000ULL, perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(nc.idr_count == 2u && reasm.pending_idr_recovery,
          "pending_idr_recovery from frame_id gap must retry FORCE_IDR after cooldown");

    /* Keyframe after a gap (5173 -> 5176 KEYFRAME) clears pending_idr_recovery without new IDR */
    shdr.frame_id = 5176u;
    shdr.flags = MD_VIDEO_FLAG_KEYFRAME;
    md_video_reasm_push_shard(&reasm, &shdr, tiny, 1420000ULL,
                              perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(fc.count == 4u && nc.idr_count == 2u && !reasm.pending_idr_recovery,
          "keyframe after gap must clear pending_idr_recovery without emitting another IDR");

    /* (d) Adaptive LAN reassembler timing (5 ms RTT -> 9 ms init tick, 16 ms NACK, 100 ms deadline) */
    md_video_reasm_reset(&reasm);
    md_video_reasm_set_rtt_us(&reasm, 5000u);
    memset(&nc, 0, sizeof(nc));
    memset(&fc, 0, sizeof(fc));

    shdr.frame_id = 70u;
    shdr.data_shards = 4u;
    shdr.flags = 0u;
    shdr.shard_idx = 0u;
    md_video_reasm_push_shard(&reasm, &shdr, tiny, 2000000ULL,
                              perf_collect_frame, &fc, perf_collect_nack, &nc);
    shdr.frame_id = 71u;
    shdr.data_shards = 1u;
    shdr.flags = 0u;
    shdr.shard_idx = 0u;
    md_video_reasm_push_shard(&reasm, &shdr, tiny, 2004000ULL,
                              perf_collect_frame, &fc, perf_collect_nack, &nc);
    /* At +10 ms (>= 9 ms init wait for 5 ms RTT): NACK #1 fires */
    md_video_reasm_tick_ex(&reasm, 2010000ULL, perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(nc.count == 1u, "5 ms LAN initial NACK must fire at +10 ms (init wait 9 ms)");
    /* At +27 ms (+17 ms after NACK #1 >= 16 ms LAN NACK interval): NACK #2 fires */
    md_video_reasm_tick_ex(&reasm, 2027000ULL, perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(nc.count == 2u, "5 ms LAN NACK retry must fire at +17 ms (16 ms spacing)");
    /* At +105 ms (>= 100 ms adaptive LAN deadline): frame 70 expires and flushes frame 71 */
    md_video_reasm_tick_ex(&reasm, 2105000ULL, perf_collect_frame, &fc, perf_collect_nack, &nc);
    CHECK(fc.count == 1u && fc.frame_ids[0] == 71u && nc.idr_count == 1u,
          "5 ms LAN adaptive 100 ms deadline must expire stalled frame 70 and flush frame 71");

    /* (e) target_fps up to 240 preserved cleanly */
    md_abr_init(&abr, MD_PATH_LAN, MD_QUALITY_CRISP_TEXT, 65000u, 240u);
    CHECK(abr.base_fps == 240u && abr.target_fps == 240u,
          "md_abr_init must preserve target_fps up to 240");
    MdStreamConfig fps_cfg;
    memset(&fps_cfg, 0, sizeof(fps_cfg));
    fps_cfg.target_fps = 165u;
    fps_cfg.max_bitrate_kbps = 65000u;
    fps_cfg.preset = MD_QUALITY_CRISP_TEXT;
    md_abr_set_stream_config(&abr, &fps_cfg);
    CHECK(abr.base_fps == 165u && abr.target_fps == 165u,
          "md_abr_set_stream_config must preserve target_fps up to 240");
    md_abr_init(&abr, MD_PATH_LAN, MD_QUALITY_CRISP_TEXT, 65000u, 90u);
    CHECK(abr.base_fps == 90u && abr.target_fps == 90u,
          "md_abr_init must preserve 90 fps");
    md_abr_init(&abr, MD_PATH_LAN, MD_QUALITY_CRISP_TEXT, 65000u, 300u);
    CHECK(abr.base_fps == 60u && abr.target_fps == 60u,
          "md_abr_init must reject out-of-range > 240 fps back to 60");

    md_video_reasm_destroy(&reasm);
    md_fec_sender_destroy(&sender);
}

/* Real JSONL streaming parse microbenchmark for scripts/bench_vs_go.py */
static int bench_jsonl_file(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) {
        fprintf(stderr, "stat(%s) failed: %s\n", path, strerror(errno));
        return 1;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "fopen(%s) failed: %s\n", path, strerror(errno));
        return 1;
    }
    static char io_buf[1024 * 1024];
    setvbuf(f, io_buf, _IOFBF, sizeof(io_buf));

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    char *line = NULL;
    size_t cap = 0;
    ssize_t nread = 0;
    uint64_t lines = 0;
    while ((nread = getline(&line, &cap, f)) != -1) {
        while (nread > 0 && (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
            nread--;
        }
        if (nread == 0) continue;
        yyjson_doc *doc = yyjson_read(line, (size_t)nread, 0);
        if (doc) {
            lines++;
            yyjson_doc_free(doc);
        }
    }
    free(line);
    fclose(f);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed_ms = ((double)(t1.tv_sec - t0.tv_sec) * 1000.0) +
                        ((double)(t1.tv_nsec - t0.tv_nsec) / 1e6);
    double mb = (double)st.st_size / 1e6;
    double mb_per_s = elapsed_ms > 0.0 ? (mb / (elapsed_ms / 1000.0)) : 0.0;
    printf("{\"bytes\":%lld,\"lines\":%llu,\"elapsed_ms\":%.3f,\"mb_per_s\":%.2f}\n",
           (long long)st.st_size, (unsigned long long)lines, elapsed_ms, mb_per_s);
    return 0;
}

int main(int argc, char **argv) {
#ifdef _WIN32
    fc_win32_net_init();
#endif
    if (argc == 3 && strcmp(argv[1], "--bench-jsonl") == 0) {
        return bench_jsonl_file(argv[2]);
    }

    RUN_TEST(test_util_and_yyjson);
    RUN_TEST(test_constant_time_auth);
    RUN_TEST(test_websocket_helpers);
    RUN_TEST(test_immer_patches);
    RUN_TEST(test_tls_spki_pin);
    RUN_TEST(test_pairing_and_webfs);
    RUN_TEST(test_codex_rollout_parser);
    RUN_TEST(test_claude_transcript_parser);
    RUN_TEST(test_concurrency_tsan);
    RUN_TEST(test_ws_permessage_deflate);
    RUN_TEST(test_activity_gate);
    RUN_TEST(test_pair_code_exchange);
    RUN_TEST(test_gui_transforms);
    RUN_TEST(test_gui_image_pipeline);
    RUN_TEST(test_gui_key_combo_parser);
    RUN_TEST(test_gui_snapshots_and_compact_ax);
    RUN_TEST(test_gui_http_304_409_and_wire);
    RUN_TEST(test_gui_ocr_core);
    RUN_TEST(test_antigravity_model_resolution);
    RUN_TEST(test_http_peer_conn_caps);
    RUN_TEST(test_android_host_protocol);
    RUN_TEST(test_screen_native_res_and_high_bitrate_caps);
    RUN_TEST(test_screen_perf_nack_flush_idr_and_abr_hysteresis);
    RUN_TEST(test_screen_wifi_abr_fec_gap_and_240fps);

    printf("\ntest_core summary: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
