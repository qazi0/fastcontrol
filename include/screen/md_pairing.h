#ifndef FASTCONTROL_SCREEN_MD_PAIRING_H
#define FASTCONTROL_SCREEN_MD_PAIRING_H

#include "screen/md_crypto.h"
#include "screen/md_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MD_MAX_PAIRED_DEVICES 32u
#define MD_SHORT_CODE_LEN     16u /* "XXXX-XXXX-XXXX\0" */
#define MD_PAIRING_TTL_S      180u
#define MD_PAIRING_URI_MAX    512u
#define MD_QR_MAX_MODULES     177u

typedef struct MdPairedDevice {
    uint8_t x25519_pk[MD_KEY_LEN];
    uint8_t ed25519_pk[MD_ED25519_PK_LEN];
    uint8_t client_hint[MD_CLIENT_HINT_LEN];
    char device_name[MD_MAX_NAME_LEN];
    uint64_t paired_at_unix;
    uint64_t last_seen_unix;
    uint64_t last_handshake_seq;
    bool revoked;
} MdPairedDevice;

typedef struct MdPairingOffer {
    uint8_t token[MD_TOKEN_LEN];
    char short_code[MD_SHORT_CODE_LEN];
    uint64_t created_at_unix;
    uint64_t expires_at_unix;
    bool active;
} MdPairingOffer;

typedef struct MdPairingUriData {
    uint8_t host_x25519_pk[MD_KEY_LEN];
    uint8_t host_ed25519_pk[MD_ED25519_PK_LEN];
    uint8_t token[MD_TOKEN_LEN];
    MdEndpoint lan_ep;
    MdEndpoint tailscale_ep;
    char host_name[MD_MAX_NAME_LEN];
    bool has_lan;
    bool has_tailscale;
} MdPairingUriData;

typedef struct MdDeviceStore {
    MdPairedDevice devices[MD_MAX_PAIRED_DEVICES];
    size_t count;
    char file_path[512];
    char token_fp[16];
} MdDeviceStore;

/* Pairing offer lifecycle (single-use, 180s TTL). */
MdStatus md_pairing_offer_create(MdPairingOffer *offer, uint32_t ttl_s);
MdStatus md_pairing_offer_verify_and_consume(MdPairingOffer *offer,
                                             const uint8_t token[MD_TOKEN_LEN],
                                             uint64_t now_unix);
void md_pairing_offer_clear(MdPairingOffer *offer);

/* Encode/decode machdesk://pair?... URI for QR codes. */
MdStatus md_pairing_uri_encode(const MdPairingUriData *data,
                               char *out_uri,
                               size_t out_cap,
                               size_t *out_len);
MdStatus md_pairing_uri_decode(const char *uri, MdPairingUriData *out_data);

/* Base64url helpers for keys and tokens. */
MdStatus md_b64url_encode(const uint8_t *in, size_t in_len, char *out, size_t out_cap);
MdStatus md_b64url_decode(const char *in, uint8_t *out, size_t out_cap, size_t *out_len);

/* Short pairing code helpers (human fallback for manual entry). */
MdStatus md_short_code_from_token(const uint8_t token[MD_TOKEN_LEN],
                                  char out_code[MD_SHORT_CODE_LEN]);

/* Generate QR matrix (out_modules[y * size + x] = 0 or 1). */
MdStatus md_qr_generate(const char *text,
                        uint8_t *out_modules,
                        size_t out_cap,
                        int *out_size);

/* Persistent paired-device registry (atomic 0600 file storage). */
void md_device_store_init(MdDeviceStore *store, const char *file_path);
void md_device_store_set_token_fp(MdDeviceStore *store, const char *token_fp12);
MdStatus md_device_store_load(MdDeviceStore *store);
MdStatus md_device_store_save(const MdDeviceStore *store);

const MdPairedDevice *md_device_store_find_by_pk(const MdDeviceStore *store,
                                                 const uint8_t x25519_pk[MD_KEY_LEN]);
const MdPairedDevice *md_device_store_find_by_hint(const MdDeviceStore *store,
                                                   const uint8_t hint[MD_CLIENT_HINT_LEN]);
MdStatus md_device_store_upsert(MdDeviceStore *store, const MdPairedDevice *dev);
MdStatus md_device_store_revoke(MdDeviceStore *store, const uint8_t x25519_pk[MD_KEY_LEN]);
MdStatus md_device_store_advance_seq(MdDeviceStore *store,
                                     const uint8_t x25519_pk[MD_KEY_LEN],
                                     uint64_t new_seq,
                                     uint64_t now_unix);

/* Persistent host identity load/save (0600 atomic file fallback when Keychain unavailable). */
MdStatus md_identity_load_or_create(const char *file_path, MdIdentity *out_id);
MdStatus md_identity_save(const char *file_path, const MdIdentity *id);

#ifdef __cplusplus
}
#endif

#endif /* FASTCONTROL_SCREEN_MD_PAIRING_H */
