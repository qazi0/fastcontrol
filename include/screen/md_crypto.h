#ifndef FASTCONTROL_SCREEN_MD_CRYPTO_H
#define FASTCONTROL_SCREEN_MD_CRYPTO_H

#include "screen/md_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MD_KEY_LEN          32u
#define MD_HASH_LEN         64u
#define MD_ED25519_SEED_LEN 32u
#define MD_ED25519_SK_LEN   64u
#define MD_ED25519_PK_LEN   32u
#define MD_ED25519_SIG_LEN  64u
#define MD_TOKEN_LEN        16u
#define MD_CLIENT_HINT_LEN  8u
#define MD_REAUTH_TAG_LEN   16u
#define MD_NOISE_IK_MSG1_OVERHEAD (32u + 32u + 16u + 16u) /* e(32) + enc(s,32+16) + payload_tag(16) */
#define MD_NOISE_IK_MSG2_OVERHEAD (32u + 16u)             /* e(32) + payload_tag(16) */

typedef struct MdIdentity {
    uint8_t x25519_sk[MD_KEY_LEN];
    uint8_t x25519_pk[MD_KEY_LEN];
    uint8_t ed25519_seed[MD_ED25519_SEED_LEN];
    uint8_t ed25519_sk[MD_ED25519_SK_LEN];
    uint8_t ed25519_pk[MD_ED25519_PK_LEN];
    uint8_t client_hint[MD_CLIENT_HINT_LEN];
} MdIdentity;

/* Noise_IK_25519_ChaChaPoly_BLAKE2b handshake state (64-byte BLAKE2b chaining key per Noise 5.2). */
typedef struct MdNoiseHandshake {
    uint8_t ck[MD_HASH_LEN];
    uint8_t h[MD_HASH_LEN];
    uint8_t e_sk[MD_KEY_LEN];
    uint8_t e_pk[MD_KEY_LEN];
    uint8_t re_pk[MD_KEY_LEN];
    uint8_t rs_pk[MD_KEY_LEN];
    uint8_t static_dh[MD_KEY_LEN];
    bool is_initiator;
    bool initialized;
} MdNoiseHandshake;

/* Active encrypted transport session with 64-packet anti-replay window. */
typedef struct MdCryptoSession {
    uint64_t session_id;
    uint8_t k_send[MD_KEY_LEN];
    uint8_t k_recv[MD_KEY_LEN];
    uint8_t peer_x25519_pk[MD_KEY_LEN];
    uint8_t static_dh[MD_KEY_LEN];
    uint64_t send_counter;
    uint64_t recv_highest;
    uint64_t recv_bitmap;
    bool recv_seen_any;
    bool valid;
} MdCryptoSession;

/* OS CSPRNG, constant-time compare, secure wipe. */
MdStatus md_random_bytes(uint8_t *buf, size_t len);
void md_secure_wipe(void *buf, size_t len);
bool md_ct_equal(const uint8_t *a, const uint8_t *b, size_t len);

/* Device identity management. */
MdStatus md_identity_generate(MdIdentity *id);
MdStatus md_identity_from_seeds(const uint8_t x25519_sk[MD_KEY_LEN],
                                const uint8_t ed25519_seed[MD_ED25519_SEED_LEN],
                                MdIdentity *id);
void md_identity_compute_hint(const uint8_t x25519_pk[MD_KEY_LEN],
                              uint8_t out_hint[MD_CLIENT_HINT_LEN]);
void md_identity_wipe(MdIdentity *id);

/* Ed25519 RFC 8032 signatures (for pairing key-binding proof). */
void md_ed25519_sign(const MdIdentity *id,
                     const uint8_t *msg,
                     size_t msg_len,
                     uint8_t out_sig[MD_ED25519_SIG_LEN]);
bool md_ed25519_verify(const uint8_t ed25519_pk[MD_ED25519_PK_LEN],
                       const uint8_t *msg,
                       size_t msg_len,
                       const uint8_t sig[MD_ED25519_SIG_LEN]);

/* Build canonical pairing binding message: domain || host_x25519_pk || client_x25519_pk || token. */
void md_pairing_binding_digest(const uint8_t host_x25519_pk[MD_KEY_LEN],
                               const uint8_t client_x25519_pk[MD_KEY_LEN],
                               const uint8_t pair_token[MD_TOKEN_LEN],
                               uint8_t out_digest[MD_KEY_LEN]);

/* Noise_IK_25519_ChaChaPoly_BLAKE2b handshake (1-RTT, carries 0-RTT init payload). */
MdStatus md_noise_ik_write_msg1(MdNoiseHandshake *hs,
                                const MdIdentity *client_id,
                                const uint8_t host_x25519_pk[MD_KEY_LEN],
                                const uint8_t *payload,
                                size_t payload_len,
                                uint8_t *out_msg,
                                size_t out_cap,
                                size_t *out_len);

MdStatus md_noise_ik_read_msg1(MdNoiseHandshake *hs,
                               const MdIdentity *host_id,
                               const uint8_t *msg,
                               size_t msg_len,
                               uint8_t out_client_x25519_pk[MD_KEY_LEN],
                               uint8_t *out_payload,
                               size_t payload_cap,
                               size_t *out_payload_len);

MdStatus md_noise_ik_write_msg2(MdNoiseHandshake *hs,
                                const MdIdentity *host_id,
                                uint64_t session_id,
                                const uint8_t *payload,
                                size_t payload_len,
                                uint8_t *out_msg,
                                size_t out_cap,
                                size_t *out_len,
                                MdCryptoSession *out_session);

MdStatus md_noise_ik_read_msg2(MdNoiseHandshake *hs,
                               const MdIdentity *client_id,
                               uint64_t expected_session_id,
                               const uint8_t *msg,
                               size_t msg_len,
                               uint8_t *out_payload,
                               size_t payload_cap,
                               size_t *out_payload_len,
                               MdCryptoSession *out_session);

void md_noise_handshake_wipe(MdNoiseHandshake *hs);
void md_crypto_session_wipe(MdCryptoSession *sess);

/* RFC 8439 ChaCha20-Poly1305 packet encryption/decryption with AAD and anti-replay. */
MdStatus md_session_encrypt(MdCryptoSession *sess,
                            const uint8_t *aad,
                            size_t aad_len,
                            const uint8_t *plaintext,
                            size_t plaintext_len,
                            uint64_t *out_counter,
                            uint8_t *out_ciphertext,
                            size_t out_cap,
                            size_t *out_len);

MdStatus md_session_decrypt(MdCryptoSession *sess,
                            uint64_t counter,
                            const uint8_t *aad,
                            size_t aad_len,
                            const uint8_t *ciphertext,
                            size_t ciphertext_len,
                            uint8_t *out_plaintext,
                            size_t out_cap,
                            size_t *out_len);

/* Static-DH keyed BLAKE2b tag for unspoofable Resume Probe / Reauth Hint. */
MdStatus md_compute_static_dh(const uint8_t local_x25519_sk[MD_KEY_LEN],
                              const uint8_t remote_x25519_pk[MD_KEY_LEN],
                              uint8_t out_shared[MD_KEY_LEN]);

void md_compute_reauth_tag(const uint8_t static_dh[MD_KEY_LEN],
                           const char *domain,
                           uint64_t session_id,
                           uint64_t nonce,
                           uint8_t out_tag[MD_REAUTH_TAG_LEN]);

bool md_verify_reauth_tag(const uint8_t static_dh[MD_KEY_LEN],
                          const char *domain,
                          uint64_t session_id,
                          uint64_t nonce,
                          const uint8_t tag[MD_REAUTH_TAG_LEN]);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_MD_CRYPTO_H */
