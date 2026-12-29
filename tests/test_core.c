/*
 * High-density C17 invariant, security, concurrency, and JSONL microbenchmark
 * suite for fastcontrol.
 *
 * Strictly -std=c17 -Wall -Wextra -Wpedantic -Wshadow -Werror, zero leaks.
 */

#include "types.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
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

    printf("\ntest_core summary: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
