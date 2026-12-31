/*
 * fastcontrol: Pure Security.framework + CommonCrypto X.509 SPKI SHA-256 Pinning
 * Matches OpenSSL i2d_X509_PUBKEY + EVP_sha256 in src/tls.c byte-for-byte with zero OpenSSL dependency.
 */

#import "FcIosSpki.h"
#import <CommonCrypto/CommonDigest.h>
#include <cstring>

static bool normalize_pin_hex64(const char *in, char out[65]) {
    if (!in || !out) return false;
    if (std::strlen(in) != 64u) return false;
    for (size_t i = 0u; i < 64u; ++i) {
        char c = in[i];
        if (c >= '0' && c <= '9') {
            out[i] = c;
        } else if (c >= 'a' && c <= 'f') {
            out[i] = c;
        } else if (c >= 'A' && c <= 'F') {
            out[i] = (char)(c - 'A' + 'a');
        } else {
            return false;
        }
    }
    out[64] = '\0';
    return true;
}

static bool ct_eq_64(const char a[65], const char b[65]) {
    uint8_t diff = 0u;
    for (size_t i = 0u; i < 64u; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0u;
}

struct DerSlice {
    const uint8_t *data;
    size_t len;
};

static bool der_read_tlv(DerSlice *cursor,
                         uint8_t *out_tag,
                         DerSlice *out_whole,
                         DerSlice *out_value) {
    if (!cursor || cursor->len < 2u) return false;
    const uint8_t *start = cursor->data;
    size_t avail = cursor->len;
    uint8_t tag = start[0];
    uint8_t len_byte = start[1];
    size_t hdr_len = 2u;
    size_t val_len = 0u;

    if ((len_byte & 0x80u) == 0u) {
        val_len = (size_t)len_byte;
    } else {
        size_t n_octets = (size_t)(len_byte & 0x7Fu);
        if (n_octets == 0u || n_octets > 4u || avail < 2u + n_octets) {
            return false;
        }
        hdr_len = 2u + n_octets;
        for (size_t i = 0u; i < n_octets; ++i) {
            val_len = (val_len << 8u) | (size_t)start[2u + i];
        }
    }

    if (val_len > avail - hdr_len) {
        return false;
    }
    size_t total = hdr_len + val_len;
    if (out_tag) *out_tag = tag;
    if (out_whole) {
        out_whole->data = start;
        out_whole->len = total;
    }
    if (out_value) {
        out_value->data = start + hdr_len;
        out_value->len = val_len;
    }
    cursor->data = start + total;
    cursor->len = avail - total;
    return true;
}

bool fc_ios_cert_der_spki_pin(const uint8_t *cert_der,
                              size_t cert_der_len,
                              char out_pin_hex[65]) {
    if (!cert_der || cert_der_len < 16u || !out_pin_hex) return false;
    out_pin_hex[0] = '\0';

    DerSlice root = {cert_der, cert_der_len};
    uint8_t tag = 0u;
    DerSlice cert_val = {NULL, 0u};
    if (!der_read_tlv(&root, &tag, NULL, &cert_val) || tag != 0x30u) {
        return false;
    }

    DerSlice tbs_val = {NULL, 0u};
    if (!der_read_tlv(&cert_val, &tag, NULL, &tbs_val) || tag != 0x30u) {
        return false;
    }

    /* TBSCertificate:
     *   [0] version OPTIONAL (tag 0xA0)
     *   serialNumber
     *   signature
     *   issuer
     *   validity
     *   subject
     *   subjectPublicKeyInfo (SEQUENCE 0x30)
     */
    DerSlice field_whole = {NULL, 0u};
    DerSlice field_val = {NULL, 0u};
    if (!der_read_tlv(&tbs_val, &tag, &field_whole, &field_val)) {
        return false;
    }
    int skipped = 0;
    if (tag == 0xA0u) {
        /* Explicit version tag present; skip serialNumber..subject (5 elements). */
        skipped = 0;
    } else {
        /* Version omitted (v1 cert); first element was already serialNumber. */
        skipped = 1;
    }
    while (skipped < 5) {
        if (!der_read_tlv(&tbs_val, &tag, &field_whole, &field_val)) {
            return false;
        }
        skipped++;
    }

    DerSlice spki_whole = {NULL, 0u};
    if (!der_read_tlv(&tbs_val, &tag, &spki_whole, NULL) || tag != 0x30u || spki_whole.len == 0u) {
        return false;
    }

    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(spki_whole.data, (CC_LONG)spki_whole.len, digest);
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0u; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        out_pin_hex[i * 2u] = kHex[(digest[i] >> 4u) & 0x0Fu];
        out_pin_hex[i * 2u + 1u] = kHex[digest[i] & 0x0Fu];
    }
    out_pin_hex[64] = '\0';
    return true;
}

bool fc_ios_cert_der_matches_spki_pin(const uint8_t *cert_der,
                                      size_t cert_der_len,
                                      const char *expected_pin_hex) {
    if (!cert_der || cert_der_len == 0u || !expected_pin_hex) return false;
    char want[65];
    if (!normalize_pin_hex64(expected_pin_hex, want)) return false;
    char actual[65];
    if (!fc_ios_cert_der_spki_pin(cert_der, cert_der_len, actual)) return false;
    return ct_eq_64(actual, want);
}

bool fc_ios_trust_spki_pin(SecTrustRef trust, char out_pin_hex[65]) {
    if (!trust || !out_pin_hex) return false;
    out_pin_hex[0] = '\0';
    CFArrayRef chain = SecTrustCopyCertificateChain(trust);
    if (!chain || CFArrayGetCount(chain) <= 0) {
        if (chain) CFRelease(chain);
        return false;
    }
    SecCertificateRef leaf = (SecCertificateRef)CFArrayGetValueAtIndex(chain, 0);
    if (!leaf) {
        CFRelease(chain);
        return false;
    }
    CFDataRef cert_data = SecCertificateCopyData(leaf);
    CFRelease(chain);
    if (!cert_data) return false;
    bool ok = fc_ios_cert_der_spki_pin(
        (const uint8_t *)CFDataGetBytePtr(cert_data),
        (size_t)CFDataGetLength(cert_data),
        out_pin_hex);
    CFRelease(cert_data);
    return ok;
}

bool fc_ios_trust_matches_spki_pin(SecTrustRef trust, const char *expected_pin_hex) {
    if (!trust || !expected_pin_hex || !expected_pin_hex[0]) return false;
    char want[65];
    if (!normalize_pin_hex64(expected_pin_hex, want)) return false;
    char actual[65];
    if (!fc_ios_trust_spki_pin(trust, actual)) return false;
    return ct_eq_64(actual, want);
}
