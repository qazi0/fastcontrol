#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#elif !defined(_WIN32)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#endif

#include "screen/md_crypto.h"
#include "screen/md_wire.h"
#include "md_endian.h"
#include "md_internal.h"

#include "monocypher-ed25519.h"
#include "monocypher.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/random.h>
#endif

#define MD_NOISE_PROTO_NAME     "Noise_IK_25519_ChaChaPoly_BLAKE2b"
#define MD_NOISE_MAX_MSG_LEN    65535u
#define MD_BLAKE2B_BLOCK_LEN    128u
#define MD_PAIR_BIND_DOMAIN     "machdesk-pair-bind-v1"
#define MD_CLIENT_HINT_DOMAIN   "machdesk-client-hint-v1"

void md_blake2b_256(const uint8_t *data, size_t len, uint8_t out[MD_KEY_LEN]) {
    if (!out) {
        return;
    }
    crypto_blake2b(out, MD_KEY_LEN, data, len);
}

static bool md_is_all_zero_32(const uint8_t buf[32]) {
    uint8_t acc = 0u;
    for (size_t i = 0u; i < 32u; ++i) {
        acc |= buf[i];
    }
    return acc == 0u;
}

static void md_hmac_blake2b(uint8_t out[MD_HASH_LEN],
                            const uint8_t *key,
                            size_t key_len,
                            const uint8_t *data1,
                            size_t data1_len,
                            const uint8_t *data2,
                            size_t data2_len) {
    uint8_t key_block[MD_BLAKE2B_BLOCK_LEN];
    uint8_t pad[MD_BLAKE2B_BLOCK_LEN];
    uint8_t inner_hash[MD_HASH_LEN];
    crypto_blake2b_ctx ctx;

    memset(key_block, 0, sizeof(key_block));
    if (key_len > MD_BLAKE2B_BLOCK_LEN) {
        crypto_blake2b(key_block, MD_HASH_LEN, key, key_len);
    } else if (key_len > 0u) {
        memcpy(key_block, key, key_len);
    }

    for (size_t i = 0u; i < MD_BLAKE2B_BLOCK_LEN; ++i) {
        pad[i] = (uint8_t)(key_block[i] ^ 0x36u);
    }
    crypto_blake2b_init(&ctx, MD_HASH_LEN);
    crypto_blake2b_update(&ctx, pad, sizeof(pad));
    if (data1_len > 0u) {
        crypto_blake2b_update(&ctx, data1, data1_len);
    }
    if (data2_len > 0u) {
        crypto_blake2b_update(&ctx, data2, data2_len);
    }
    crypto_blake2b_final(&ctx, inner_hash);

    for (size_t i = 0u; i < MD_BLAKE2B_BLOCK_LEN; ++i) {
        pad[i] = (uint8_t)(key_block[i] ^ 0x5cu);
    }
    crypto_blake2b_init(&ctx, MD_HASH_LEN);
    crypto_blake2b_update(&ctx, pad, sizeof(pad));
    crypto_blake2b_update(&ctx, inner_hash, sizeof(inner_hash));
    crypto_blake2b_final(&ctx, out);

    crypto_wipe(key_block, sizeof(key_block));
    crypto_wipe(pad, sizeof(pad));
    crypto_wipe(inner_hash, sizeof(inner_hash));
    crypto_wipe(&ctx, sizeof(ctx));
}

/* Noise 4.3 HKDF with HASHLEN = 64 (BLAKE2b): preserves full 64-byte outputs. */
static void md_hkdf2_blake2b(const uint8_t ck[MD_HASH_LEN],
                             const uint8_t *ikm,
                             size_t ikm_len,
                             uint8_t out1[MD_HASH_LEN],
                             uint8_t out2[MD_HASH_LEN]) {
    uint8_t temp_key[MD_HASH_LEN];
    const uint8_t one = 0x01u;
    const uint8_t two = 0x02u;

    md_hmac_blake2b(temp_key, ck, MD_HASH_LEN, ikm, ikm_len, NULL, 0u);
    md_hmac_blake2b(out1, temp_key, sizeof(temp_key), &one, 1u, NULL, 0u);
    md_hmac_blake2b(out2, temp_key, sizeof(temp_key), out1, MD_HASH_LEN, &two, 1u);

    crypto_wipe(temp_key, sizeof(temp_key));
}

static void md_noise_mix_hash(uint8_t h[MD_HASH_LEN], const uint8_t *data, size_t len) {
    crypto_blake2b_ctx ctx;
    crypto_blake2b_init(&ctx, MD_HASH_LEN);
    crypto_blake2b_update(&ctx, h, MD_HASH_LEN);
    if (len > 0u) {
        crypto_blake2b_update(&ctx, data, len);
    }
    crypto_blake2b_final(&ctx, h);
    crypto_wipe(&ctx, sizeof(ctx));
}

/* Noise 5.2 MixKey: ck retains full 64 bytes; cipher key truncates output2 to 32 bytes. */
static void md_noise_mix_key(uint8_t ck[MD_HASH_LEN],
                             const uint8_t *ikm,
                             size_t ikm_len,
                             uint8_t out_k[MD_KEY_LEN]) {
    uint8_t new_ck[MD_HASH_LEN];
    uint8_t temp_k[MD_HASH_LEN];
    md_hkdf2_blake2b(ck, ikm, ikm_len, new_ck, temp_k);
    memcpy(ck, new_ck, MD_HASH_LEN);
    memcpy(out_k, temp_k, MD_KEY_LEN);
    crypto_wipe(new_ck, sizeof(new_ck));
    crypto_wipe(temp_k, sizeof(temp_k));
}

static void md_make_ietf_nonce(uint64_t counter, uint8_t nonce[12]) {
    nonce[0] = 0u;
    nonce[1] = 0u;
    nonce[2] = 0u;
    nonce[3] = 0u;
    md_put_u64_le(nonce + 4u, counter);
}

static void md_aead_ietf_encrypt(const uint8_t key[MD_KEY_LEN],
                                 uint64_t counter,
                                 const uint8_t *aad,
                                 size_t aad_len,
                                 const uint8_t *pt,
                                 size_t pt_len,
                                 uint8_t *ct,
                                 uint8_t mac[MD_AEAD_TAG_LEN]) {
    uint8_t nonce[12];
    crypto_aead_ctx ctx;
    md_make_ietf_nonce(counter, nonce);
    crypto_aead_init_ietf(&ctx, key, nonce);
    crypto_aead_write(&ctx, ct, mac, aad, aad_len, pt, pt_len);
    crypto_wipe(&ctx, sizeof(ctx));
    crypto_wipe(nonce, sizeof(nonce));
}

static int md_aead_ietf_decrypt(const uint8_t key[MD_KEY_LEN],
                                uint64_t counter,
                                const uint8_t *aad,
                                size_t aad_len,
                                const uint8_t *ct,
                                size_t pt_len,
                                const uint8_t mac[MD_AEAD_TAG_LEN],
                                uint8_t *pt) {
    uint8_t nonce[12];
    crypto_aead_ctx ctx;
    md_make_ietf_nonce(counter, nonce);
    crypto_aead_init_ietf(&ctx, key, nonce);
    int rc = crypto_aead_read(&ctx, pt, mac, aad, aad_len, ct, pt_len);
    crypto_wipe(&ctx, sizeof(ctx));
    crypto_wipe(nonce, sizeof(nonce));
    return rc;
}

static void md_noise_encrypt_and_hash(const uint8_t k[MD_KEY_LEN],
                                      uint64_t *nonce_ctr,
                                      uint8_t h[MD_HASH_LEN],
                                      const uint8_t *pt,
                                      size_t pt_len,
                                      uint8_t *out_ct_tag) {
    md_aead_ietf_encrypt(k, *nonce_ctr, h, MD_HASH_LEN, pt, pt_len,
                         out_ct_tag, out_ct_tag + pt_len);
    *nonce_ctr += 1u;
    md_noise_mix_hash(h, out_ct_tag, pt_len + MD_AEAD_TAG_LEN);
}

static MdStatus md_noise_decrypt_and_hash(const uint8_t k[MD_KEY_LEN],
                                          uint64_t *nonce_ctr,
                                          uint8_t h[MD_HASH_LEN],
                                          const uint8_t *in_ct_tag,
                                          size_t ct_tag_len,
                                          uint8_t *out_pt) {
    if (ct_tag_len < MD_AEAD_TAG_LEN) {
        return MD_ERR_PROTOCOL;
    }
    size_t pt_len = ct_tag_len - MD_AEAD_TAG_LEN;
    if (md_aead_ietf_decrypt(k, *nonce_ctr, h, MD_HASH_LEN,
                             in_ct_tag, pt_len, in_ct_tag + pt_len, out_pt) != 0) {
        if (pt_len > 0u && out_pt) {
            crypto_wipe(out_pt, pt_len);
        }
        return MD_ERR_AUTH;
    }
    *nonce_ctr += 1u;
    md_noise_mix_hash(h, in_ct_tag, ct_tag_len);
    return MD_OK;
}

static void md_noise_init_ik(MdNoiseHandshake *hs,
                             const uint8_t host_x25519_pk[MD_KEY_LEN],
                             bool is_initiator) {
    memset(hs, 0, sizeof(*hs));
    const char *name = MD_NOISE_PROTO_NAME;
    size_t name_len = strlen(name);
    /* Noise 5.2 InitializeSymmetric: strlen(protocol_name) <= HASHLEN(64):
     * h = protocol_name || zeros to 64 bytes; ck = h. */
    memcpy(hs->h, name, name_len);
    memcpy(hs->ck, hs->h, MD_HASH_LEN);
    /* Empty prologue MixHash. */
    md_noise_mix_hash(hs->h, NULL, 0u);
    /* Pre-message: <- s (responder static public key). */
    md_noise_mix_hash(hs->h, host_x25519_pk, MD_KEY_LEN);
    hs->is_initiator = is_initiator;
    hs->initialized = true;
}

MdStatus md_random_bytes(uint8_t *buf, size_t len) {
    if (len == 0u) {
        return MD_OK;
    }
    if (!buf) {
        return MD_ERR_INVALID_ARG;
    }
#if defined(_WIN32)
    size_t off = 0u;
    while (off < len) {
        ULONG chunk = (len - off > 0x7FFFFFFFu) ? 0x7FFFFFFFu : (ULONG)(len - off);
        NTSTATUS status = BCryptGenRandom(NULL, buf + off, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        if (status != 0) {
            return MD_ERR_IO;
        }
        off += (size_t)chunk;
    }
    return MD_OK;
#elif defined(__APPLE__) || defined(__ANDROID__)
    arc4random_buf(buf, len);
    return MD_OK;
#else
    size_t off = 0u;
#if defined(__linux__)
    while (off < len) {
        ssize_t got = getrandom(buf + off, len - off, 0u);
        if (got > 0) {
            off += (size_t)got;
            continue;
        }
        if (got < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    if (off == len) {
        return MD_OK;
    }
#endif
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) {
        return MD_ERR_IO;
    }
    while (off < len) {
        ssize_t got = read(fd, buf + off, len - off);
        if (got > 0) {
            off += (size_t)got;
        } else if (got < 0 && errno == EINTR) {
            continue;
        } else {
            close(fd);
            return MD_ERR_IO;
        }
    }
    close(fd);
    return MD_OK;
#endif
}

void md_secure_wipe(void *buf, size_t len) {
    if (buf && len > 0u) {
        crypto_wipe(buf, len);
    }
}

bool md_ct_equal(const uint8_t *a, const uint8_t *b, size_t len) {
    if (len == 0u) {
        return true;
    }
    if (!a || !b) {
        return false;
    }
    if (len == 16u) {
        return crypto_verify16(a, b) == 0;
    }
    if (len == 32u) {
        return crypto_verify32(a, b) == 0;
    }
    if (len == 64u) {
        return crypto_verify64(a, b) == 0;
    }
    volatile uint8_t diff = 0u;
    for (size_t i = 0u; i < len; ++i) {
        diff = (uint8_t)(diff | (uint8_t)(a[i] ^ b[i]));
    }
    return diff == 0u;
}

void md_identity_compute_hint(const uint8_t x25519_pk[MD_KEY_LEN],
                              uint8_t out_hint[MD_CLIENT_HINT_LEN]) {
    if (!x25519_pk || !out_hint) {
        return;
    }
    crypto_blake2b_ctx ctx;
    crypto_blake2b_init(&ctx, MD_CLIENT_HINT_LEN);
    crypto_blake2b_update(&ctx, (const uint8_t *)MD_CLIENT_HINT_DOMAIN,
                          strlen(MD_CLIENT_HINT_DOMAIN));
    crypto_blake2b_update(&ctx, x25519_pk, MD_KEY_LEN);
    crypto_blake2b_final(&ctx, out_hint);
    crypto_wipe(&ctx, sizeof(ctx));
}

MdStatus md_identity_from_seeds(const uint8_t x25519_sk[MD_KEY_LEN],
                                const uint8_t ed25519_seed[MD_ED25519_SEED_LEN],
                                MdIdentity *id) {
    if (!x25519_sk || !ed25519_seed || !id) {
        return MD_ERR_INVALID_ARG;
    }
    uint8_t tmp_seed[MD_ED25519_SEED_LEN];
    memcpy(id->x25519_sk, x25519_sk, MD_KEY_LEN);
    crypto_x25519_public_key(id->x25519_pk, id->x25519_sk);

    memcpy(id->ed25519_seed, ed25519_seed, MD_ED25519_SEED_LEN);
    memcpy(tmp_seed, ed25519_seed, MD_ED25519_SEED_LEN);
    /* crypto_ed25519_key_pair wipes tmp_seed internally. */
    crypto_ed25519_key_pair(id->ed25519_sk, id->ed25519_pk, tmp_seed);
    md_identity_compute_hint(id->x25519_pk, id->client_hint);
    return MD_OK;
}

MdStatus md_identity_generate(MdIdentity *id) {
    if (!id) {
        return MD_ERR_INVALID_ARG;
    }
    uint8_t x_sk[MD_KEY_LEN];
    uint8_t ed_seed[MD_ED25519_SEED_LEN];
    MdStatus st = md_random_bytes(x_sk, sizeof(x_sk));
    if (st == MD_OK) {
        st = md_random_bytes(ed_seed, sizeof(ed_seed));
    }
    if (st == MD_OK) {
        st = md_identity_from_seeds(x_sk, ed_seed, id);
    }
    crypto_wipe(x_sk, sizeof(x_sk));
    crypto_wipe(ed_seed, sizeof(ed_seed));
    return st;
}

void md_identity_wipe(MdIdentity *id) {
    if (id) {
        crypto_wipe(id, sizeof(*id));
    }
}

void md_ed25519_sign(const MdIdentity *id,
                     const uint8_t *msg,
                     size_t msg_len,
                     uint8_t out_sig[MD_ED25519_SIG_LEN]) {
    if (!id || !out_sig || (msg_len > 0u && !msg)) {
        return;
    }
    crypto_ed25519_sign(out_sig, id->ed25519_sk, msg, msg_len);
}

bool md_ed25519_verify(const uint8_t ed25519_pk[MD_ED25519_PK_LEN],
                       const uint8_t *msg,
                       size_t msg_len,
                       const uint8_t sig[MD_ED25519_SIG_LEN]) {
    if (!ed25519_pk || !sig || (msg_len > 0u && !msg)) {
        return false;
    }
    return crypto_ed25519_check(sig, ed25519_pk, msg, msg_len) == 0;
}

void md_pairing_binding_digest(const uint8_t host_x25519_pk[MD_KEY_LEN],
                               const uint8_t client_x25519_pk[MD_KEY_LEN],
                               const uint8_t pair_token[MD_TOKEN_LEN],
                               uint8_t out_digest[MD_KEY_LEN]) {
    if (!host_x25519_pk || !client_x25519_pk || !pair_token || !out_digest) {
        return;
    }
    crypto_blake2b_ctx ctx;
    crypto_blake2b_init(&ctx, MD_KEY_LEN);
    crypto_blake2b_update(&ctx, (const uint8_t *)MD_PAIR_BIND_DOMAIN,
                          strlen(MD_PAIR_BIND_DOMAIN));
    crypto_blake2b_update(&ctx, host_x25519_pk, MD_KEY_LEN);
    crypto_blake2b_update(&ctx, client_x25519_pk, MD_KEY_LEN);
    crypto_blake2b_update(&ctx, pair_token, MD_TOKEN_LEN);
    crypto_blake2b_final(&ctx, out_digest);
    crypto_wipe(&ctx, sizeof(ctx));
}

MdStatus md_compute_static_dh(const uint8_t local_x25519_sk[MD_KEY_LEN],
                              const uint8_t remote_x25519_pk[MD_KEY_LEN],
                              uint8_t out_shared[MD_KEY_LEN]) {
    if (!local_x25519_sk || !remote_x25519_pk || !out_shared) {
        return MD_ERR_INVALID_ARG;
    }
    crypto_x25519(out_shared, local_x25519_sk, remote_x25519_pk);
    if (md_is_all_zero_32(out_shared)) {
        crypto_wipe(out_shared, MD_KEY_LEN);
        return MD_ERR_CRYPTO;
    }
    return MD_OK;
}

void md_compute_reauth_tag(const uint8_t static_dh[MD_KEY_LEN],
                           const char *domain,
                           uint64_t session_id,
                           uint64_t nonce,
                           uint8_t out_tag[MD_REAUTH_TAG_LEN]) {
    if (!static_dh || !out_tag) {
        return;
    }
    uint8_t buf[16];
    const uint8_t sep = 0u;
    md_put_u64_le(buf + 0u, session_id);
    md_put_u64_le(buf + 8u, nonce);

    crypto_blake2b_ctx ctx;
    crypto_blake2b_keyed_init(&ctx, MD_REAUTH_TAG_LEN, static_dh, MD_KEY_LEN);
    if (domain && domain[0] != '\0') {
        crypto_blake2b_update(&ctx, (const uint8_t *)domain, strlen(domain));
    }
    crypto_blake2b_update(&ctx, &sep, 1u);
    crypto_blake2b_update(&ctx, buf, sizeof(buf));
    crypto_blake2b_final(&ctx, out_tag);
    crypto_wipe(&ctx, sizeof(ctx));
}

bool md_verify_reauth_tag(const uint8_t static_dh[MD_KEY_LEN],
                          const char *domain,
                          uint64_t session_id,
                          uint64_t nonce,
                          const uint8_t tag[MD_REAUTH_TAG_LEN]) {
    if (!static_dh || !tag) {
        return false;
    }
    uint8_t expected[MD_REAUTH_TAG_LEN];
    md_compute_reauth_tag(static_dh, domain, session_id, nonce, expected);
    bool ok = md_ct_equal(expected, tag, MD_REAUTH_TAG_LEN);
    crypto_wipe(expected, sizeof(expected));
    return ok;
}

MdStatus md_noise_ik_write_msg1(MdNoiseHandshake *hs,
                                const MdIdentity *client_id,
                                const uint8_t host_x25519_pk[MD_KEY_LEN],
                                const uint8_t *payload,
                                size_t payload_len,
                                uint8_t *out_msg,
                                size_t out_cap,
                                size_t *out_len) {
    if (!hs || !client_id || !host_x25519_pk || !out_msg || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (payload_len > 0u && !payload) {
        return MD_ERR_INVALID_ARG;
    }
    if (payload_len > MD_NOISE_MAX_MSG_LEN - MD_NOISE_IK_MSG1_OVERHEAD) {
        return MD_ERR_INVALID_ARG;
    }
    size_t total = MD_NOISE_IK_MSG1_OVERHEAD + payload_len;
    if (out_cap < total) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }

    md_noise_init_ik(hs, host_x25519_pk, true);
    memcpy(hs->rs_pk, host_x25519_pk, MD_KEY_LEN);

    MdStatus st = md_random_bytes(hs->e_sk, MD_KEY_LEN);
    if (st != MD_OK) {
        md_noise_handshake_wipe(hs);
        return st;
    }
    crypto_x25519_public_key(hs->e_pk, hs->e_sk);

    /* Token: e */
    memcpy(out_msg, hs->e_pk, MD_KEY_LEN);
    md_noise_mix_hash(hs->h, hs->e_pk, MD_KEY_LEN);

    /* Token: es = DH(e, rs) */
    uint8_t dh_es[MD_KEY_LEN];
    uint8_t k[MD_KEY_LEN];
    uint64_t n = 0u;
    st = md_compute_static_dh(hs->e_sk, host_x25519_pk, dh_es);
    if (st != MD_OK) {
        crypto_wipe(dh_es, sizeof(dh_es));
        md_noise_handshake_wipe(hs);
        return st;
    }
    md_noise_mix_key(hs->ck, dh_es, MD_KEY_LEN, k);
    crypto_wipe(dh_es, sizeof(dh_es));

    /* Token: s (encrypted static public key) */
    md_noise_encrypt_and_hash(k, &n, hs->h, client_id->x25519_pk, MD_KEY_LEN, out_msg + 32u);

    /* Token: ss = DH(s, rs) */
    st = md_compute_static_dh(client_id->x25519_sk, host_x25519_pk, hs->static_dh);
    if (st != MD_OK) {
        crypto_wipe(k, sizeof(k));
        md_noise_handshake_wipe(hs);
        return st;
    }
    md_noise_mix_key(hs->ck, hs->static_dh, MD_KEY_LEN, k);
    n = 0u;

    /* Encrypt payload */
    md_noise_encrypt_and_hash(k, &n, hs->h, payload, payload_len, out_msg + 80u);
    crypto_wipe(k, sizeof(k));

    *out_len = total;
    return MD_OK;
}

MdStatus md_noise_ik_read_msg1(MdNoiseHandshake *hs,
                               const MdIdentity *host_id,
                               const uint8_t *msg,
                               size_t msg_len,
                               uint8_t out_client_x25519_pk[MD_KEY_LEN],
                               uint8_t *out_payload,
                               size_t payload_cap,
                               size_t *out_payload_len) {
    if (!hs || !host_id || !msg || !out_client_x25519_pk || !out_payload_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (msg_len < MD_NOISE_IK_MSG1_OVERHEAD || msg_len > MD_NOISE_MAX_MSG_LEN) {
        return MD_ERR_PROTOCOL;
    }
    size_t payload_len = msg_len - MD_NOISE_IK_MSG1_OVERHEAD;
    if (payload_len > payload_cap || (payload_len > 0u && !out_payload)) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }

    md_noise_init_ik(hs, host_id->x25519_pk, false);

    /* Token: e */
    memcpy(hs->re_pk, msg, MD_KEY_LEN);
    md_noise_mix_hash(hs->h, hs->re_pk, MD_KEY_LEN);

    /* Token: es = DH(s_host, re) */
    uint8_t dh_es[MD_KEY_LEN];
    uint8_t k[MD_KEY_LEN];
    uint64_t n = 0u;
    MdStatus st = md_compute_static_dh(host_id->x25519_sk, hs->re_pk, dh_es);
    if (st != MD_OK) {
        crypto_wipe(dh_es, sizeof(dh_es));
        md_noise_handshake_wipe(hs);
        return st;
    }
    md_noise_mix_key(hs->ck, dh_es, MD_KEY_LEN, k);
    crypto_wipe(dh_es, sizeof(dh_es));

    /* Token: s */
    st = md_noise_decrypt_and_hash(k, &n, hs->h, msg + 32u, 48u, hs->rs_pk);
    if (st != MD_OK) {
        crypto_wipe(k, sizeof(k));
        md_noise_handshake_wipe(hs);
        return st;
    }

    /* Token: ss = DH(s_host, rs_client) */
    st = md_compute_static_dh(host_id->x25519_sk, hs->rs_pk, hs->static_dh);
    if (st != MD_OK) {
        crypto_wipe(k, sizeof(k));
        md_noise_handshake_wipe(hs);
        return st;
    }
    md_noise_mix_key(hs->ck, hs->static_dh, MD_KEY_LEN, k);
    n = 0u;

    /* Decrypt payload */
    st = md_noise_decrypt_and_hash(k, &n, hs->h, msg + 80u, payload_len + MD_AEAD_TAG_LEN,
                                   out_payload);
    crypto_wipe(k, sizeof(k));
    if (st != MD_OK) {
        md_noise_handshake_wipe(hs);
        return st;
    }

    memcpy(out_client_x25519_pk, hs->rs_pk, MD_KEY_LEN);
    *out_payload_len = payload_len;
    return MD_OK;
}

MdStatus md_noise_ik_write_msg2(MdNoiseHandshake *hs,
                                const MdIdentity *host_id,
                                uint64_t session_id,
                                const uint8_t *payload,
                                size_t payload_len,
                                uint8_t *out_msg,
                                size_t out_cap,
                                size_t *out_len,
                                MdCryptoSession *out_session) {
    (void)host_id;
    if (!hs || !hs->initialized || hs->is_initiator || !out_msg || !out_len || !out_session) {
        return MD_ERR_INVALID_ARG;
    }
    if (payload_len > 0u && !payload) {
        return MD_ERR_INVALID_ARG;
    }
    if (payload_len > MD_NOISE_MAX_MSG_LEN - MD_NOISE_IK_MSG2_OVERHEAD) {
        return MD_ERR_INVALID_ARG;
    }
    size_t total = MD_NOISE_IK_MSG2_OVERHEAD + payload_len;
    if (out_cap < total) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }

    MdStatus st = md_random_bytes(hs->e_sk, MD_KEY_LEN);
    if (st != MD_OK) {
        return st;
    }
    crypto_x25519_public_key(hs->e_pk, hs->e_sk);

    /* Token: e */
    memcpy(out_msg, hs->e_pk, MD_KEY_LEN);
    md_noise_mix_hash(hs->h, hs->e_pk, MD_KEY_LEN);

    /* Token: ee = DH(e_host, re_client) */
    uint8_t dh_ee[MD_KEY_LEN];
    uint8_t dh_se[MD_KEY_LEN];
    uint8_t k[MD_KEY_LEN];
    uint64_t n = 0u;
    st = md_compute_static_dh(hs->e_sk, hs->re_pk, dh_ee);
    if (st != MD_OK) {
        crypto_wipe(dh_ee, sizeof(dh_ee));
        return st;
    }
    md_noise_mix_key(hs->ck, dh_ee, MD_KEY_LEN, k);
    crypto_wipe(dh_ee, sizeof(dh_ee));

    /* Token: se = DH(e_host, rs_client) */
    st = md_compute_static_dh(hs->e_sk, hs->rs_pk, dh_se);
    if (st != MD_OK) {
        crypto_wipe(dh_se, sizeof(dh_se));
        crypto_wipe(k, sizeof(k));
        return st;
    }
    md_noise_mix_key(hs->ck, dh_se, MD_KEY_LEN, k);
    crypto_wipe(dh_se, sizeof(dh_se));

    /* Standard Noise IK Msg 2: encrypt payload directly under current h (no extra MixHash). */
    md_noise_encrypt_and_hash(k, &n, hs->h, payload, payload_len, out_msg + 32u);
    crypto_wipe(k, sizeof(k));

    /* Split transport keys (Noise 5.2): full 64-byte HKDF outputs truncated to 32-byte keys. */
    uint8_t t1[MD_HASH_LEN];
    uint8_t t2[MD_HASH_LEN];
    md_hkdf2_blake2b(hs->ck, NULL, 0u, t1, t2);

    memset(out_session, 0, sizeof(*out_session));
    out_session->session_id = session_id;
    memcpy(out_session->k_send, t2, MD_KEY_LEN);
    memcpy(out_session->k_recv, t1, MD_KEY_LEN);
    memcpy(out_session->peer_x25519_pk, hs->rs_pk, MD_KEY_LEN);
    memcpy(out_session->static_dh, hs->static_dh, MD_KEY_LEN);
    out_session->send_counter = 0u;
    out_session->recv_highest = 0u;
    out_session->recv_bitmap = 0u;
    out_session->recv_seen_any = false;
    out_session->valid = true;

    crypto_wipe(t1, sizeof(t1));
    crypto_wipe(t2, sizeof(t2));

    *out_len = total;
    return MD_OK;
}

MdStatus md_noise_ik_read_msg2(MdNoiseHandshake *hs,
                               const MdIdentity *client_id,
                               uint64_t expected_session_id,
                               const uint8_t *msg,
                               size_t msg_len,
                               uint8_t *out_payload,
                               size_t payload_cap,
                               size_t *out_payload_len,
                               MdCryptoSession *out_session) {
    if (!hs || !hs->initialized || !hs->is_initiator || !client_id ||
        !msg || !out_payload_len || !out_session) {
        return MD_ERR_INVALID_ARG;
    }
    if (msg_len < MD_NOISE_IK_MSG2_OVERHEAD || msg_len > MD_NOISE_MAX_MSG_LEN) {
        return MD_ERR_PROTOCOL;
    }
    size_t payload_len = msg_len - MD_NOISE_IK_MSG2_OVERHEAD;
    if (payload_len > payload_cap || (payload_len > 0u && !out_payload)) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }

    /* Work on a local copy so failed spoofed Msg2 packets do not corrupt pending handshake. */
    MdNoiseHandshake local = *hs;

    /* Token: e */
    memcpy(local.re_pk, msg, MD_KEY_LEN);
    md_noise_mix_hash(local.h, local.re_pk, MD_KEY_LEN);

    /* Token: ee = DH(e_client, re_host) */
    uint8_t dh_ee[MD_KEY_LEN];
    uint8_t dh_se[MD_KEY_LEN];
    uint8_t k[MD_KEY_LEN];
    uint64_t n = 0u;
    MdStatus st = md_compute_static_dh(local.e_sk, local.re_pk, dh_ee);
    if (st != MD_OK) {
        crypto_wipe(dh_ee, sizeof(dh_ee));
        crypto_wipe(&local, sizeof(local));
        return st;
    }
    md_noise_mix_key(local.ck, dh_ee, MD_KEY_LEN, k);
    crypto_wipe(dh_ee, sizeof(dh_ee));

    /* Token: se = DH(s_client, re_host) */
    st = md_compute_static_dh(client_id->x25519_sk, local.re_pk, dh_se);
    if (st != MD_OK) {
        crypto_wipe(dh_se, sizeof(dh_se));
        crypto_wipe(k, sizeof(k));
        crypto_wipe(&local, sizeof(local));
        return st;
    }
    md_noise_mix_key(local.ck, dh_se, MD_KEY_LEN, k);
    crypto_wipe(dh_se, sizeof(dh_se));

    st = md_noise_decrypt_and_hash(k, &n, local.h, msg + 32u,
                                   payload_len + MD_AEAD_TAG_LEN, out_payload);
    crypto_wipe(k, sizeof(k));
    if (st != MD_OK) {
        crypto_wipe(&local, sizeof(local));
        return st;
    }

    uint8_t t1[MD_HASH_LEN];
    uint8_t t2[MD_HASH_LEN];
    md_hkdf2_blake2b(local.ck, NULL, 0u, t1, t2);

    memset(out_session, 0, sizeof(*out_session));
    out_session->session_id = expected_session_id;
    memcpy(out_session->k_send, t1, MD_KEY_LEN);
    memcpy(out_session->k_recv, t2, MD_KEY_LEN);
    memcpy(out_session->peer_x25519_pk, local.rs_pk, MD_KEY_LEN);
    memcpy(out_session->static_dh, local.static_dh, MD_KEY_LEN);
    out_session->send_counter = 0u;
    out_session->recv_highest = 0u;
    out_session->recv_bitmap = 0u;
    out_session->recv_seen_any = false;
    out_session->valid = true;

    *hs = local;
    crypto_wipe(&local, sizeof(local));
    crypto_wipe(t1, sizeof(t1));
    crypto_wipe(t2, sizeof(t2));

    *out_payload_len = payload_len;
    return MD_OK;
}

void md_noise_handshake_wipe(MdNoiseHandshake *hs) {
    if (hs) {
        crypto_wipe(hs, sizeof(*hs));
    }
}

void md_crypto_session_wipe(MdCryptoSession *sess) {
    if (sess) {
        crypto_wipe(sess, sizeof(*sess));
    }
}

MdStatus md_session_encrypt(MdCryptoSession *sess,
                            const uint8_t *aad,
                            size_t aad_len,
                            const uint8_t *plaintext,
                            size_t plaintext_len,
                            uint64_t *out_counter,
                            uint8_t *out_ciphertext,
                            size_t out_cap,
                            size_t *out_len) {
    if (!sess || !sess->valid || !out_counter || !out_ciphertext || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (plaintext_len > 0u && !plaintext) {
        return MD_ERR_INVALID_ARG;
    }
    if (aad_len > 0u && !aad) {
        return MD_ERR_INVALID_ARG;
    }
    if (sess->send_counter == UINT64_MAX) {
        return MD_ERR_CRYPTO;
    }
    if (plaintext_len > SIZE_MAX - MD_AEAD_TAG_LEN) {
        return MD_ERR_INVALID_ARG;
    }
    size_t need = plaintext_len + MD_AEAD_TAG_LEN;
    if (out_cap < need) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }

    uint64_t ctr = sess->send_counter;
    md_aead_ietf_encrypt(sess->k_send, ctr, aad, aad_len,
                         plaintext, plaintext_len,
                         out_ciphertext, out_ciphertext + plaintext_len);
    sess->send_counter = ctr + 1u;
    *out_counter = ctr;
    *out_len = need;
    return MD_OK;
}

MdStatus md_session_decrypt(MdCryptoSession *sess,
                            uint64_t counter,
                            const uint8_t *aad,
                            size_t aad_len,
                            const uint8_t *ciphertext,
                            size_t ciphertext_len,
                            uint8_t *out_plaintext,
                            size_t out_cap,
                            size_t *out_len) {
    if (!sess || !sess->valid || !ciphertext || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    if (aad_len > 0u && !aad) {
        return MD_ERR_INVALID_ARG;
    }
    if (ciphertext_len < MD_AEAD_TAG_LEN) {
        return MD_ERR_PROTOCOL;
    }
    size_t pt_len = ciphertext_len - MD_AEAD_TAG_LEN;
    if (pt_len > out_cap || (pt_len > 0u && !out_plaintext)) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }

    /* Read-only anti-replay precheck (state only mutates after AEAD verify succeeds). */
    if (sess->recv_seen_any && counter <= sess->recv_highest) {
        uint64_t diff = sess->recv_highest - counter;
        if (diff >= 64u || (sess->recv_bitmap & (1ULL << diff)) != 0u) {
            return MD_ERR_REPLAY;
        }
    }

    if (md_aead_ietf_decrypt(sess->k_recv, counter, aad, aad_len,
                             ciphertext, pt_len, ciphertext + pt_len,
                             out_plaintext) != 0) {
        if (pt_len > 0u && out_plaintext) {
            crypto_wipe(out_plaintext, pt_len);
        }
        return MD_ERR_AUTH;
    }

    /* Commit counter to 64-bit sliding replay window. */
    if (!sess->recv_seen_any) {
        sess->recv_seen_any = true;
        sess->recv_highest = counter;
        sess->recv_bitmap = 1ULL;
    } else if (counter > sess->recv_highest) {
        uint64_t shift = counter - sess->recv_highest;
        if (shift >= 64u) {
            sess->recv_bitmap = 1ULL;
        } else {
            sess->recv_bitmap = (sess->recv_bitmap << shift) | 1ULL;
        }
        sess->recv_highest = counter;
    } else {
        uint64_t diff = sess->recv_highest - counter;
        sess->recv_bitmap |= (1ULL << diff);
    }

    *out_len = pt_len;
    return MD_OK;
}
