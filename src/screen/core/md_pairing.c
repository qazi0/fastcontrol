#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#elif !defined(_WIN32)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#endif

#include "screen/md_pairing.h"
#include "md_endian.h"

#include "qrcodegen.h"

#if defined(_WIN32)
#include "fc_win32_compat.h"
#else
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static const char MD_B64URL_ALPHA[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static const char MD_BASE32_HUMAN[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";

static int md_b64url_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '-') return 62;
    if (c == '_') return 63;
    return -1;
}

static int md_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    return -1;
}

static bool md_is_unreserved_uri(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '-' || c == '_' || c == '.' || c == '~';
}

MdStatus md_b64url_encode(const uint8_t *in, size_t in_len, char *out, size_t out_cap) {
    if ((!in && in_len > 0u) || !out) {
        return MD_ERR_INVALID_ARG;
    }
    size_t full_groups = in_len / 3u;
    size_t rem = in_len % 3u;
    size_t out_len = full_groups * 4u + (rem == 1u ? 2u : (rem == 2u ? 3u : 0u));
    if (out_cap < out_len + 1u) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }

    size_t o = 0u;
    size_t i = 0u;
    while (i + 3u <= in_len) {
        uint32_t v = ((uint32_t)in[i] << 16u) | ((uint32_t)in[i + 1u] << 8u) | (uint32_t)in[i + 2u];
        out[o++] = MD_B64URL_ALPHA[(v >> 18u) & 0x3Fu];
        out[o++] = MD_B64URL_ALPHA[(v >> 12u) & 0x3Fu];
        out[o++] = MD_B64URL_ALPHA[(v >> 6u) & 0x3Fu];
        out[o++] = MD_B64URL_ALPHA[v & 0x3Fu];
        i += 3u;
    }
    if (rem == 1u) {
        uint32_t v = (uint32_t)in[i] << 16u;
        out[o++] = MD_B64URL_ALPHA[(v >> 18u) & 0x3Fu];
        out[o++] = MD_B64URL_ALPHA[(v >> 12u) & 0x3Fu];
    } else if (rem == 2u) {
        uint32_t v = ((uint32_t)in[i] << 16u) | ((uint32_t)in[i + 1u] << 8u);
        out[o++] = MD_B64URL_ALPHA[(v >> 18u) & 0x3Fu];
        out[o++] = MD_B64URL_ALPHA[(v >> 12u) & 0x3Fu];
        out[o++] = MD_B64URL_ALPHA[(v >> 6u) & 0x3Fu];
    }
    out[o] = '\0';
    return MD_OK;
}

MdStatus md_b64url_decode(const char *in, uint8_t *out, size_t out_cap, size_t *out_len) {
    if (!in || !out || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    size_t len = strlen(in);
    while (len > 0u && in[len - 1u] == '=') {
        --len;
    }
    size_t rem = len % 4u;
    if (rem == 1u) {
        return MD_ERR_PROTOCOL;
    }
    size_t expected = (len / 4u) * 3u + (rem == 2u ? 1u : (rem == 3u ? 2u : 0u));
    if (out_cap < expected) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }

    size_t o = 0u;
    size_t i = 0u;
    while (i + 4u <= len) {
        int a = md_b64url_val(in[i]);
        int b = md_b64url_val(in[i + 1u]);
        int c = md_b64url_val(in[i + 2u]);
        int d = md_b64url_val(in[i + 3u]);
        if (a < 0 || b < 0 || c < 0 || d < 0) {
            return MD_ERR_PROTOCOL;
        }
        uint32_t v = ((uint32_t)a << 18u) | ((uint32_t)b << 12u) |
                     ((uint32_t)c << 6u) | (uint32_t)d;
        out[o++] = (uint8_t)((v >> 16u) & 0xFFu);
        out[o++] = (uint8_t)((v >> 8u) & 0xFFu);
        out[o++] = (uint8_t)(v & 0xFFu);
        i += 4u;
    }
    if (rem == 2u) {
        int a = md_b64url_val(in[i]);
        int b = md_b64url_val(in[i + 1u]);
        if (a < 0 || b < 0 || (b & 0x0F) != 0) {
            return MD_ERR_PROTOCOL;
        }
        uint32_t v = ((uint32_t)a << 18u) | ((uint32_t)b << 12u);
        out[o++] = (uint8_t)((v >> 16u) & 0xFFu);
    } else if (rem == 3u) {
        int a = md_b64url_val(in[i]);
        int b = md_b64url_val(in[i + 1u]);
        int c = md_b64url_val(in[i + 2u]);
        if (a < 0 || b < 0 || c < 0 || (c & 0x03) != 0) {
            return MD_ERR_PROTOCOL;
        }
        uint32_t v = ((uint32_t)a << 18u) | ((uint32_t)b << 12u) | ((uint32_t)c << 6u);
        out[o++] = (uint8_t)((v >> 16u) & 0xFFu);
        out[o++] = (uint8_t)((v >> 8u) & 0xFFu);
    }
    *out_len = o;
    return MD_OK;
}

MdStatus md_short_code_from_token(const uint8_t token[MD_TOKEN_LEN],
                                  char out_code[MD_SHORT_CODE_LEN]) {
    if (!token || !out_code) {
        return MD_ERR_INVALID_ARG;
    }
    /* Extract 12 x 5-bit symbols (60 bits) from the 128-bit pairing token. */
    size_t bit_pos = 0u;
    size_t out_idx = 0u;
    for (size_t sym = 0u; sym < 12u; ++sym) {
        if (sym == 4u || sym == 8u) {
            out_code[out_idx++] = '-';
        }
        size_t byte_idx = bit_pos / 8u;
        size_t bit_off = bit_pos % 8u;
        uint16_t two_bytes = (uint16_t)(((uint16_t)token[byte_idx] << 8u) |
                                        (uint16_t)token[byte_idx + 1u]);
        uint8_t val = (uint8_t)((two_bytes >> (11u - bit_off)) & 0x1Fu);
        out_code[out_idx++] = MD_BASE32_HUMAN[val];
        bit_pos += 5u;
    }
    out_code[out_idx] = '\0';
    return MD_OK;
}

MdStatus md_pairing_offer_create(MdPairingOffer *offer, uint32_t ttl_s) {
    if (!offer) {
        return MD_ERR_INVALID_ARG;
    }
    memset(offer, 0, sizeof(*offer));
    MdStatus st = md_random_bytes(offer->token, MD_TOKEN_LEN);
    if (st != MD_OK) {
        return st;
    }
    st = md_short_code_from_token(offer->token, offer->short_code);
    if (st != MD_OK) {
        md_pairing_offer_clear(offer);
        return st;
    }
    uint32_t effective_ttl = (ttl_s == 0u) ? MD_PAIRING_TTL_S : ttl_s;
    offer->created_at_unix = md_now_unix_s();
    offer->expires_at_unix = offer->created_at_unix + (uint64_t)effective_ttl;
    offer->active = true;
    return MD_OK;
}

MdStatus md_pairing_offer_verify_and_consume(MdPairingOffer *offer,
                                             const uint8_t token[MD_TOKEN_LEN],
                                             uint64_t now_unix) {
    if (!offer || !token) {
        return MD_ERR_INVALID_ARG;
    }
    if (!offer->active) {
        return MD_ERR_AUTH;
    }
    if (now_unix >= offer->expires_at_unix) {
        md_pairing_offer_clear(offer);
        return MD_ERR_EXPIRED;
    }
    if (!md_ct_equal(offer->token, token, MD_TOKEN_LEN)) {
        return MD_ERR_AUTH;
    }
    md_pairing_offer_clear(offer);
    return MD_OK;
}

void md_pairing_offer_clear(MdPairingOffer *offer) {
    if (offer) {
        md_secure_wipe(offer, sizeof(*offer));
    }
}

static MdStatus md_uri_append(char *dst, size_t cap, size_t *pos, const char *s) {
    size_t n = strlen(s);
    if (*pos + n + 1u > cap) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    memcpy(dst + *pos, s, n);
    *pos += n;
    dst[*pos] = '\0';
    return MD_OK;
}

static MdStatus md_uri_append_pct(char *dst, size_t cap, size_t *pos, const char *s) {
    static const char HEX[] = "0123456789ABCDEF";
    for (size_t i = 0u; s[i] != '\0'; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (md_is_unreserved_uri(c)) {
            if (*pos + 2u > cap) {
                return MD_ERR_BUFFER_TOO_SMALL;
            }
            dst[(*pos)++] = (char)c;
        } else {
            if (*pos + 4u > cap) {
                return MD_ERR_BUFFER_TOO_SMALL;
            }
            dst[(*pos)++] = '%';
            dst[(*pos)++] = HEX[(c >> 4u) & 0x0Fu];
            dst[(*pos)++] = HEX[c & 0x0Fu];
        }
    }
    dst[*pos] = '\0';
    return MD_OK;
}

static MdStatus md_uri_decode_pct(const char *src,
                                  size_t src_len,
                                  char *dst,
                                  size_t dst_cap,
                                  size_t *out_len) {
    if (dst_cap == 0u || !out_len) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    size_t o = 0u;
    for (size_t i = 0u; i < src_len; ++i) {
        unsigned char uch = (unsigned char)src[i];
        if (uch == 0u) {
            return MD_ERR_PROTOCOL;
        }
        if (uch == '%') {
            if (i + 2u >= src_len) {
                return MD_ERR_PROTOCOL;
            }
            int hi = md_hex_val(src[i + 1u]);
            int lo = md_hex_val(src[i + 2u]);
            if (hi < 0 || lo < 0) {
                return MD_ERR_PROTOCOL;
            }
            int val = (hi << 4) | lo;
            if (val == 0) {
                /* Reject %00 embedded NUL bytes explicitly. */
                return MD_ERR_PROTOCOL;
            }
            uch = (unsigned char)val;
            i += 2u;
        } else if (uch == '+') {
            uch = (unsigned char)' ';
        }
        if (o + 1u >= dst_cap) {
            return MD_ERR_BUFFER_TOO_SMALL;
        }
        dst[o++] = (char)uch;
    }
    dst[o] = '\0';
    *out_len = o;
    return MD_OK;
}

static MdStatus md_parse_endpoint_str(const char *s, MdPathKind kind, MdEndpoint *ep) {
    if (!s || s[0] == '\0' || !ep) {
        return MD_ERR_PROTOCOL;
    }
    memset(ep, 0, sizeof(*ep));
    const char *colon = strrchr(s, ':');
    if (!colon || colon == s || colon[1] == '\0') {
        return MD_ERR_PROTOCOL;
    }
    size_t host_len = (size_t)(colon - s);
    if (host_len >= MD_MAX_HOST_LEN) {
        return MD_ERR_PROTOCOL;
    }
    char *endptr = NULL;
    unsigned long port = strtoul(colon + 1, &endptr, 10);
    if (!endptr || *endptr != '\0' || port == 0ul || port > 65535ul) {
        return MD_ERR_PROTOCOL;
    }
    memcpy(ep->host, s, host_len);
    ep->host[host_len] = '\0';
    ep->port = (uint16_t)port;
    ep->kind = kind;
    return MD_OK;
}

MdStatus md_pairing_uri_encode(const MdPairingUriData *data,
                               char *out_uri,
                               size_t out_cap,
                               size_t *out_len) {
    if (!data || !out_uri || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    char fp_b64[64];
    char epk_b64[64];
    char tok_b64[32];
    MdStatus st = md_b64url_encode(data->host_x25519_pk, MD_KEY_LEN, fp_b64, sizeof(fp_b64));
    if (st != MD_OK) return st;
    st = md_b64url_encode(data->host_ed25519_pk, MD_ED25519_PK_LEN, epk_b64, sizeof(epk_b64));
    if (st != MD_OK) return st;
    st = md_b64url_encode(data->token, MD_TOKEN_LEN, tok_b64, sizeof(tok_b64));
    if (st != MD_OK) return st;

    size_t pos = 0u;
    if (out_cap == 0u) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    out_uri[0] = '\0';

    st = md_uri_append(out_uri, out_cap, &pos, "machdesk://pair?v=1&fp=");
    if (st != MD_OK) return st;
    st = md_uri_append(out_uri, out_cap, &pos, fp_b64);
    if (st != MD_OK) return st;
    st = md_uri_append(out_uri, out_cap, &pos, "&epk=");
    if (st != MD_OK) return st;
    st = md_uri_append(out_uri, out_cap, &pos, epk_b64);
    if (st != MD_OK) return st;
    st = md_uri_append(out_uri, out_cap, &pos, "&tok=");
    if (st != MD_OK) return st;
    st = md_uri_append(out_uri, out_cap, &pos, tok_b64);
    if (st != MD_OK) return st;

    if (data->has_lan && data->lan_ep.host[0] != '\0' && data->lan_ep.port != 0u) {
        char ep_buf[MD_MAX_HOST_LEN + 16u];
        int n = snprintf(ep_buf, sizeof(ep_buf), "%s:%u",
                         data->lan_ep.host, (unsigned)data->lan_ep.port);
        if (n < 0 || (size_t)n >= sizeof(ep_buf)) {
            return MD_ERR_INVALID_ARG;
        }
        st = md_uri_append(out_uri, out_cap, &pos, "&lan=");
        if (st != MD_OK) return st;
        st = md_uri_append_pct(out_uri, out_cap, &pos, ep_buf);
        if (st != MD_OK) return st;
    }

    if (data->has_tailscale && data->tailscale_ep.host[0] != '\0' && data->tailscale_ep.port != 0u) {
        char ep_buf[MD_MAX_HOST_LEN + 16u];
        int n = snprintf(ep_buf, sizeof(ep_buf), "%s:%u",
                         data->tailscale_ep.host, (unsigned)data->tailscale_ep.port);
        if (n < 0 || (size_t)n >= sizeof(ep_buf)) {
            return MD_ERR_INVALID_ARG;
        }
        st = md_uri_append(out_uri, out_cap, &pos, "&ts=");
        if (st != MD_OK) return st;
        st = md_uri_append_pct(out_uri, out_cap, &pos, ep_buf);
        if (st != MD_OK) return st;
    }

    if (data->host_name[0] != '\0') {
        st = md_uri_append(out_uri, out_cap, &pos, "&name=");
        if (st != MD_OK) return st;
        st = md_uri_append_pct(out_uri, out_cap, &pos, data->host_name);
        if (st != MD_OK) return st;
    }

    *out_len = pos;
    return MD_OK;
}

MdStatus md_pairing_uri_decode(const char *uri, MdPairingUriData *out_data) {
    if (!uri || !out_data) {
        return MD_ERR_INVALID_ARG;
    }
    const char *prefix = "machdesk://pair?";
    size_t prefix_len = strlen(prefix);
    if (strncmp(uri, prefix, prefix_len) != 0) {
        return MD_ERR_PROTOCOL;
    }

    memset(out_data, 0, sizeof(*out_data));
    bool got_v = false;
    bool got_fp = false;
    bool got_epk = false;
    bool got_tok = false;
    bool got_lan = false;
    bool got_ts = false;
    bool got_name = false;

    const char *p = uri + prefix_len;
    while (*p != '\0') {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', seg_len);
        if (!eq) {
            return MD_ERR_PROTOCOL;
        }
        size_t klen = (size_t)(eq - p);
        if (klen == 0u) {
            return MD_ERR_PROTOCOL;
        }
        /* Reject percent-encoding or NUL bytes in parameter names so encoded aliases
         * (e.g. %6Eame) cannot bypass duplicate singleton key checks. */
        for (size_t ki = 0u; ki < klen; ++ki) {
            if (p[ki] == '%' || p[ki] == '\0') {
                return MD_ERR_PROTOCOL;
            }
        }
        const char *val = eq + 1;
        size_t vlen = seg_len - klen - 1u;
        char decoded[256];
        size_t decoded_len = 0u;
        MdStatus st = md_uri_decode_pct(val, vlen, decoded, sizeof(decoded), &decoded_len);
        if (st != MD_OK) {
            return st;
        }

        if (klen == 1u && p[0] == 'v') {
            if (got_v) return MD_ERR_PROTOCOL;
            if (decoded_len != 1u || decoded[0] != '1') {
                return MD_ERR_UNSUPPORTED;
            }
            got_v = true;
        } else if (klen == 2u && memcmp(p, "fp", 2u) == 0) {
            if (got_fp || decoded_len == 0u) return MD_ERR_PROTOCOL;
            size_t n = 0u;
            st = md_b64url_decode(decoded, out_data->host_x25519_pk, MD_KEY_LEN, &n);
            if (st != MD_OK || n != MD_KEY_LEN) return MD_ERR_PROTOCOL;
            got_fp = true;
        } else if (klen == 3u && memcmp(p, "epk", 3u) == 0) {
            if (got_epk || decoded_len == 0u) return MD_ERR_PROTOCOL;
            size_t n = 0u;
            st = md_b64url_decode(decoded, out_data->host_ed25519_pk, MD_ED25519_PK_LEN, &n);
            if (st != MD_OK || n != MD_ED25519_PK_LEN) return MD_ERR_PROTOCOL;
            got_epk = true;
        } else if (klen == 3u && memcmp(p, "tok", 3u) == 0) {
            if (got_tok || decoded_len == 0u) return MD_ERR_PROTOCOL;
            size_t n = 0u;
            st = md_b64url_decode(decoded, out_data->token, MD_TOKEN_LEN, &n);
            if (st != MD_OK || n != MD_TOKEN_LEN) return MD_ERR_PROTOCOL;
            got_tok = true;
        } else if (klen == 3u && memcmp(p, "lan", 3u) == 0) {
            if (got_lan || decoded_len == 0u) return MD_ERR_PROTOCOL;
            st = md_parse_endpoint_str(decoded, MD_PATH_LAN, &out_data->lan_ep);
            if (st != MD_OK) return st;
            out_data->has_lan = true;
            got_lan = true;
        } else if (klen == 2u && memcmp(p, "ts", 2u) == 0) {
            if (got_ts || decoded_len == 0u) return MD_ERR_PROTOCOL;
            st = md_parse_endpoint_str(decoded, MD_PATH_TAILSCALE, &out_data->tailscale_ep);
            if (st != MD_OK) return st;
            out_data->has_tailscale = true;
            got_ts = true;
        } else if (klen == 4u && memcmp(p, "name", 4u) == 0) {
            if (got_name || decoded_len >= MD_MAX_NAME_LEN) return MD_ERR_PROTOCOL;
            memcpy(out_data->host_name, decoded, decoded_len);
            out_data->host_name[decoded_len] = '\0';
            got_name = true;
        }

        if (!amp) {
            break;
        }
        p = amp + 1;
    }

    if (!got_v || !got_fp || !got_epk || !got_tok) {
        return MD_ERR_PROTOCOL;
    }
    return MD_OK;
}

MdStatus md_qr_generate(const char *text,
                        uint8_t *out_modules,
                        size_t out_cap,
                        int *out_size) {
    if (!text || !out_modules || !out_size) {
        return MD_ERR_INVALID_ARG;
    }
    uint8_t temp_buf[qrcodegen_BUFFER_LEN_MAX];
    uint8_t qr_buf[qrcodegen_BUFFER_LEN_MAX];
    bool ok = qrcodegen_encodeText(text, temp_buf, qr_buf,
                                   qrcodegen_Ecc_MEDIUM,
                                   qrcodegen_VERSION_MIN,
                                   qrcodegen_VERSION_MAX,
                                   qrcodegen_Mask_AUTO,
                                   true);
    if (!ok) {
        return MD_ERR_INVALID_ARG;
    }
    int size = qrcodegen_getSize(qr_buf);
    if (size <= 0 || size > (int)MD_QR_MAX_MODULES) {
        return MD_ERR_PROTOCOL;
    }
    size_t needed = (size_t)size * (size_t)size;
    if (out_cap < needed) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            out_modules[(size_t)y * (size_t)size + (size_t)x] =
                qrcodegen_getModule(qr_buf, x, y) ? 1u : 0u;
        }
    }
    *out_size = size;
    return MD_OK;
}

/* ---- Atomic 0600 file helpers ---- */

#if defined(_WIN32)
static wchar_t *md_utf8_to_wide(const char *s) {
    if (!s) return NULL;
    int need = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, need) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}

static MdStatus md_atomic_write_0600(const char *path, const uint8_t *data, size_t len) {
    if (!path || path[0] == '\0') {
        return MD_ERR_INVALID_ARG;
    }
    uint8_t rand_bytes[8];
    if (md_random_bytes(rand_bytes, sizeof(rand_bytes)) != MD_OK) {
        return MD_ERR_IO;
    }
    uint64_t suffix = md_get_u64_le(rand_bytes);
    char tmp_path[600];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%llu",
                     path, (unsigned long long)suffix);
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }

    wchar_t *wtmp = md_utf8_to_wide(tmp_path);
    wchar_t *wdst = md_utf8_to_wide(path);
    if (!wtmp || !wdst) {
        free(wtmp);
        free(wdst);
        return MD_ERR_NOMEM;
    }

    HANDLE h = CreateFileW(wtmp, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        free(wtmp);
        free(wdst);
        return MD_ERR_IO;
    }

    MdStatus st = MD_OK;
    size_t off = 0u;
    while (off < len) {
        DWORD chunk = (len - off > 0x7FFFFFFFu) ? 0x7FFFFFFFu : (DWORD)(len - off);
        DWORD written = 0u;
        if (!WriteFile(h, data + off, chunk, &written, NULL) || written == 0u) {
            st = MD_ERR_IO;
            break;
        }
        off += (size_t)written;
    }
    if (st == MD_OK && !FlushFileBuffers(h)) {
        st = MD_ERR_IO;
    }
    if (!CloseHandle(h) && st == MD_OK) {
        st = MD_ERR_IO;
    }
    if (st != MD_OK) {
        (void)DeleteFileW(wtmp);
        free(wtmp);
        free(wdst);
        return st;
    }

    BOOL moved = FALSE;
    for (int attempt = 0; attempt < 4; ++attempt) {
        moved = MoveFileExW(wtmp, wdst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (moved) {
            break;
        }
        DWORD err = GetLastError();
        if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED) {
            break;
        }
        Sleep(5u);
    }
    if (!moved) {
        (void)DeleteFileW(wtmp);
        free(wtmp);
        free(wdst);
        return MD_ERR_IO;
    }

    free(wtmp);
    free(wdst);
    return MD_OK;
}
#else
static MdStatus md_write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w > 0) {
            off += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            return MD_ERR_IO;
        }
    }
    return MD_OK;
}

static MdStatus md_atomic_write_0600(const char *path, const uint8_t *data, size_t len) {
    if (!path || path[0] == '\0') {
        return MD_ERR_INVALID_ARG;
    }
    uint8_t rand_bytes[8];
    if (md_random_bytes(rand_bytes, sizeof(rand_bytes)) != MD_OK) {
        return MD_ERR_IO;
    }
    uint64_t suffix = md_get_u64_le(rand_bytes);
    char tmp_path[600];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%llu",
                     path, (unsigned long long)suffix);
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) {
        return MD_ERR_IO;
    }
    if (fchmod(fd, 0600) != 0) {
        close(fd);
        unlink(tmp_path);
        return MD_ERR_IO;
    }
    MdStatus st = md_write_all_fd(fd, data, len);
    if (st == MD_OK && fsync(fd) != 0) {
        st = MD_ERR_IO;
    }
    if (close(fd) != 0 && st == MD_OK) {
        st = MD_ERR_IO;
    }
    if (st != MD_OK) {
        unlink(tmp_path);
        return st;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return MD_ERR_IO;
    }

    /* Best-effort parent directory fsync for crash durability. */
    const char *slash = strrchr(path, '/');
    if (slash && slash > path) {
        char dir_path[512];
        size_t dlen = (size_t)(slash - path);
        if (dlen < sizeof(dir_path)) {
            memcpy(dir_path, path, dlen);
            dir_path[dlen] = '\0';
            int dfd = open(dir_path, O_RDONLY);
            if (dfd >= 0) {
                (void)fsync(dfd);
                close(dfd);
            }
        }
    }
    return MD_OK;
}
#endif

static MdStatus md_read_file_bounded(const char *path,
                                     char *out_buf,
                                     size_t out_cap,
                                     size_t *out_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT) {
            *out_len = 0u;
            return MD_ERR_NOT_PAIRED; /* Caller treats ENOENT distinctly */
        }
        return MD_ERR_IO;
    }
    size_t total = 0u;
    while (total + 1u < out_cap) {
        ssize_t r = read(fd, out_buf + total, out_cap - 1u - total);
        if (r > 0) {
            total += (size_t)r;
        } else if (r == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            close(fd);
            return MD_ERR_IO;
        }
    }
    if (total + 1u == out_cap) {
        char extra = 0;
        ssize_t r = read(fd, &extra, 1u);
        if (r > 0) {
            close(fd);
            return MD_ERR_BUFFER_TOO_SMALL;
        }
    }
    close(fd);
    out_buf[total] = '\0';
    *out_len = total;
    return MD_OK;
}

/* ---- Persistent paired device store ---- */

void md_device_store_init(MdDeviceStore *store, const char *file_path) {
    if (!store) {
        return;
    }
    memset(store, 0, sizeof(*store));
    if (file_path) {
        md_copy_cstr(store->file_path, sizeof(store->file_path), file_path);
    }
}

void md_device_store_set_token_fp(MdDeviceStore *store, const char *token_fp12) {
    if (!store) {
        return;
    }
    store->token_fp[0] = '\0';
    if (token_fp12 && token_fp12[0] != '\0') {
        md_copy_cstr(store->token_fp, sizeof(store->token_fp), token_fp12);
    }
}

MdStatus md_device_store_load(MdDeviceStore *store) {
    if (!store) {
        return MD_ERR_INVALID_ARG;
    }
    if (store->file_path[0] == '\0') {
        store->count = 0u;
        memset(store->devices, 0, sizeof(store->devices));
        return MD_OK;
    }
    char buf[16384];
    size_t len = 0u;
    MdStatus st = md_read_file_bounded(store->file_path, buf, sizeof(buf), &len);
    if (st == MD_ERR_NOT_PAIRED) {
        /* ENOENT cleanly produces an empty store. */
        store->count = 0u;
        memset(store->devices, 0, sizeof(store->devices));
        return MD_OK;
    }
    if (st != MD_OK) {
        /* Preserve *store untouched on IO or size errors. */
        return st;
    }
    if (memchr(buf, '\0', len) != NULL) {
        return MD_ERR_PROTOCOL;
    }

    MdDeviceStore *tmp = (MdDeviceStore *)calloc(1u, sizeof(MdDeviceStore));
    if (!tmp) {
        return MD_ERR_NOMEM;
    }
    md_copy_cstr(tmp->file_path, sizeof(tmp->file_path), store->file_path);
    md_copy_cstr(tmp->token_fp, sizeof(tmp->token_fp), store->token_fp);

    char *cursor = buf;
    char *nl = strchr(cursor, '\n');
    if (!nl) {
        free(tmp);
        return MD_ERR_PROTOCOL;
    }
    *nl = '\0';
    if (strcmp(cursor, "MDSTORE1") == 0) {
        /* Legacy store without token fingerprint: accept cleanly. */
    } else if (strncmp(cursor, "MDSTORE2 ", 9u) == 0) {
        const char *file_fp = cursor + 9;
        if (store->token_fp[0] != '\0' && strcmp(file_fp, store->token_fp) != 0) {
            /* FastControl pairing token rotated: invalidate prior screen registrations. */
            store->count = 0u;
            memset(store->devices, 0, sizeof(store->devices));
            free(tmp);
            return MD_OK;
        }
    } else {
        free(tmp);
        return MD_ERR_PROTOCOL;
    }
    cursor = nl + 1;

    while (*cursor != '\0') {
        nl = strchr(cursor, '\n');
        if (!nl) {
            /* Reject truncated final record missing newline terminator. */
            free(tmp);
            return MD_ERR_PROTOCOL;
        }
        *nl = '\0';
        if (*cursor != '\0') {
            if (tmp->count >= MD_MAX_PAIRED_DEVICES) {
                free(tmp);
                return MD_ERR_PROTOCOL;
            }
            char xpk_s[64];
            char epk_s[64];
            char name_s[128];
            unsigned long long paired_at = 0;
            unsigned long long last_seen = 0;
            unsigned long long last_seq = 0;
            unsigned int revoked = 0;
            int consumed = 0;
            int fields = sscanf(cursor, "%63s %63s %llu %llu %llu %u %127s%n",
                                xpk_s, epk_s, &paired_at, &last_seen,
                                &last_seq, &revoked, name_s, &consumed);
            if (fields != 7 || revoked > 1u || cursor[consumed] != '\0') {
                free(tmp);
                return MD_ERR_PROTOCOL;
            }
            MdPairedDevice dev;
            memset(&dev, 0, sizeof(dev));
            size_t n1 = 0u;
            size_t n2 = 0u;
            if (md_b64url_decode(xpk_s, dev.x25519_pk, MD_KEY_LEN, &n1) != MD_OK ||
                n1 != MD_KEY_LEN) {
                free(tmp);
                return MD_ERR_PROTOCOL;
            }
            if (md_b64url_decode(epk_s, dev.ed25519_pk, MD_ED25519_PK_LEN, &n2) != MD_OK ||
                n2 != MD_ED25519_PK_LEN) {
                free(tmp);
                return MD_ERR_PROTOCOL;
            }
            md_identity_compute_hint(dev.x25519_pk, dev.client_hint);
            dev.paired_at_unix = (uint64_t)paired_at;
            dev.last_seen_unix = (uint64_t)last_seen;
            dev.last_handshake_seq = (uint64_t)last_seq;
            dev.revoked = (revoked != 0u);
            if (strcmp(name_s, "-") != 0) {
                uint8_t name_bytes[MD_MAX_NAME_LEN];
                size_t n3 = 0u;
                if (md_b64url_decode(name_s, name_bytes, sizeof(name_bytes) - 1u, &n3) != MD_OK) {
                    free(tmp);
                    return MD_ERR_PROTOCOL;
                }
                memcpy(dev.device_name, name_bytes, n3);
                dev.device_name[n3] = '\0';
            }
            /* Reject contradictory duplicate x25519_pk records in the store file. */
            if (md_device_store_find_by_pk(tmp, dev.x25519_pk) != NULL) {
                free(tmp);
                return MD_ERR_PROTOCOL;
            }
            tmp->devices[tmp->count++] = dev;
        }
        cursor = nl + 1;
    }

    /* Commit validated store atomically. */
    store->count = tmp->count;
    memcpy(store->devices, tmp->devices, sizeof(store->devices));
    free(tmp);
    return MD_OK;
}

MdStatus md_device_store_save(const MdDeviceStore *store) {
    if (!store) {
        return MD_ERR_INVALID_ARG;
    }
    if (store->file_path[0] == '\0') {
        return MD_OK;
    }
    char buf[16384];
    size_t pos = 0u;
    int hdr_n = (store->token_fp[0] != '\0')
                    ? snprintf(buf, sizeof(buf), "MDSTORE2 %s\n", store->token_fp)
                    : snprintf(buf, sizeof(buf), "MDSTORE1\n");
    if (hdr_n < 0 || (size_t)hdr_n >= sizeof(buf)) {
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    pos = (size_t)hdr_n;

    for (size_t i = 0u; i < store->count; ++i) {
        const MdPairedDevice *d = &store->devices[i];
        char xpk_s[64];
        char epk_s[64];
        char name_s[128];
        if (md_b64url_encode(d->x25519_pk, MD_KEY_LEN, xpk_s, sizeof(xpk_s)) != MD_OK ||
            md_b64url_encode(d->ed25519_pk, MD_ED25519_PK_LEN, epk_s, sizeof(epk_s)) != MD_OK) {
            return MD_ERR_PROTOCOL;
        }
        size_t nlen = strlen(d->device_name);
        if (nlen > 0u) {
            if (md_b64url_encode((const uint8_t *)d->device_name, nlen,
                                 name_s, sizeof(name_s)) != MD_OK) {
                return MD_ERR_PROTOCOL;
            }
        } else {
            md_copy_cstr(name_s, sizeof(name_s), "-");
        }
        int line_n = snprintf(buf + pos, sizeof(buf) - pos,
                              "%s %s %llu %llu %llu %u %s\n",
                              xpk_s, epk_s,
                              (unsigned long long)d->paired_at_unix,
                              (unsigned long long)d->last_seen_unix,
                              (unsigned long long)d->last_handshake_seq,
                              d->revoked ? 1u : 0u,
                              name_s);
        if (line_n < 0 || (size_t)line_n >= sizeof(buf) - pos) {
            return MD_ERR_BUFFER_TOO_SMALL;
        }
        pos += (size_t)line_n;
    }

    return md_atomic_write_0600(store->file_path, (const uint8_t *)buf, pos);
}

const MdPairedDevice *md_device_store_find_by_pk(const MdDeviceStore *store,
                                                 const uint8_t x25519_pk[MD_KEY_LEN]) {
    if (!store || !x25519_pk) {
        return NULL;
    }
    for (size_t i = 0u; i < store->count; ++i) {
        if (md_ct_equal(store->devices[i].x25519_pk, x25519_pk, MD_KEY_LEN)) {
            return &store->devices[i];
        }
    }
    return NULL;
}

const MdPairedDevice *md_device_store_find_by_hint(const MdDeviceStore *store,
                                                   const uint8_t hint[MD_CLIENT_HINT_LEN]) {
    if (!store || !hint) {
        return NULL;
    }
    for (size_t i = 0u; i < store->count; ++i) {
        if (!store->devices[i].revoked &&
            md_ct_equal(store->devices[i].client_hint, hint, MD_CLIENT_HINT_LEN)) {
            return &store->devices[i];
        }
    }
    return NULL;
}

MdStatus md_device_store_upsert(MdDeviceStore *store, const MdPairedDevice *dev) {
    if (!store || !dev) {
        return MD_ERR_INVALID_ARG;
    }
    MdPairedDevice copy = *dev;
    md_identity_compute_hint(copy.x25519_pk, copy.client_hint);
    copy.device_name[MD_MAX_NAME_LEN - 1u] = '\0';

    for (size_t i = 0u; i < store->count; ++i) {
        if (md_ct_equal(store->devices[i].x25519_pk, copy.x25519_pk, MD_KEY_LEN)) {
            store->devices[i] = copy;
            return MD_OK;
        }
    }
    if (store->count >= MD_MAX_PAIRED_DEVICES) {
        /* Evict oldest revoked entry first, otherwise oldest last_seen entry. */
        size_t victim = 0u;
        bool found_revoked = false;
        for (size_t i = 0u; i < store->count; ++i) {
            if (store->devices[i].revoked) {
                if (!found_revoked || store->devices[i].last_seen_unix < store->devices[victim].last_seen_unix) {
                    victim = i;
                    found_revoked = true;
                }
            } else if (!found_revoked &&
                       store->devices[i].last_seen_unix < store->devices[victim].last_seen_unix) {
                victim = i;
            }
        }
        store->devices[victim] = copy;
        return MD_OK;
    }
    store->devices[store->count++] = copy;
    return MD_OK;
}

MdStatus md_device_store_revoke(MdDeviceStore *store, const uint8_t x25519_pk[MD_KEY_LEN]) {
    if (!store || !x25519_pk) {
        return MD_ERR_INVALID_ARG;
    }
    for (size_t i = 0u; i < store->count; ++i) {
        if (md_ct_equal(store->devices[i].x25519_pk, x25519_pk, MD_KEY_LEN)) {
            store->devices[i].revoked = true;
            return MD_OK;
        }
    }
    return MD_ERR_NOT_PAIRED;
}

MdStatus md_device_store_advance_seq(MdDeviceStore *store,
                                     const uint8_t x25519_pk[MD_KEY_LEN],
                                     uint64_t new_seq,
                                     uint64_t now_unix) {
    if (!store || !x25519_pk) {
        return MD_ERR_INVALID_ARG;
    }
    for (size_t i = 0u; i < store->count; ++i) {
        if (md_ct_equal(store->devices[i].x25519_pk, x25519_pk, MD_KEY_LEN)) {
            if (store->devices[i].revoked) {
                return MD_ERR_AUTH;
            }
            if (new_seq <= store->devices[i].last_handshake_seq) {
                return MD_ERR_REPLAY;
            }
            store->devices[i].last_handshake_seq = new_seq;
            store->devices[i].last_seen_unix = now_unix;
            return MD_OK;
        }
    }
    return MD_ERR_NOT_PAIRED;
}

MdStatus md_identity_save(const char *file_path, const MdIdentity *id) {
    if (!file_path || file_path[0] == '\0' || !id) {
        return MD_ERR_INVALID_ARG;
    }
    char xsk_s[64];
    char eseed_s[64];
    char buf[512];
    if (md_b64url_encode(id->x25519_sk, MD_KEY_LEN, xsk_s, sizeof(xsk_s)) != MD_OK ||
        md_b64url_encode(id->ed25519_seed, MD_ED25519_SEED_LEN,
                         eseed_s, sizeof(eseed_s)) != MD_OK) {
        md_secure_wipe(xsk_s, sizeof(xsk_s));
        md_secure_wipe(eseed_s, sizeof(eseed_s));
        return MD_ERR_PROTOCOL;
    }
    int n = snprintf(buf, sizeof(buf), "MDID1\n%s %s\n", xsk_s, eseed_s);
    md_secure_wipe(xsk_s, sizeof(xsk_s));
    md_secure_wipe(eseed_s, sizeof(eseed_s));
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        md_secure_wipe(buf, sizeof(buf));
        return MD_ERR_BUFFER_TOO_SMALL;
    }
    MdStatus st = md_atomic_write_0600(file_path, (const uint8_t *)buf, (size_t)n);
    md_secure_wipe(buf, sizeof(buf));
    return st;
}

MdStatus md_identity_load_or_create(const char *file_path, MdIdentity *out_id) {
    if (!file_path || file_path[0] == '\0' || !out_id) {
        return MD_ERR_INVALID_ARG;
    }
    char buf[512];
    size_t len = 0u;
    MdStatus st = md_read_file_bounded(file_path, buf, sizeof(buf), &len);
    if (st == MD_OK) {
        char xsk_s[64];
        char eseed_s[64];
        uint8_t x_sk[MD_KEY_LEN];
        uint8_t ed_seed[MD_ED25519_SEED_LEN];
        size_t n1 = 0u;
        size_t n2 = 0u;
        int matched = sscanf(buf, "MDID1\n%63s %63s", xsk_s, eseed_s);
        md_secure_wipe(buf, sizeof(buf));
        if (matched != 2 ||
            md_b64url_decode(xsk_s, x_sk, sizeof(x_sk), &n1) != MD_OK || n1 != MD_KEY_LEN ||
            md_b64url_decode(eseed_s, ed_seed, sizeof(ed_seed), &n2) != MD_OK ||
            n2 != MD_ED25519_SEED_LEN) {
            md_secure_wipe(x_sk, sizeof(x_sk));
            md_secure_wipe(ed_seed, sizeof(ed_seed));
            md_secure_wipe(xsk_s, sizeof(xsk_s));
            md_secure_wipe(eseed_s, sizeof(eseed_s));
            return MD_ERR_PROTOCOL;
        }
        st = md_identity_from_seeds(x_sk, ed_seed, out_id);
        md_secure_wipe(x_sk, sizeof(x_sk));
        md_secure_wipe(ed_seed, sizeof(ed_seed));
        md_secure_wipe(xsk_s, sizeof(xsk_s));
        md_secure_wipe(eseed_s, sizeof(eseed_s));
        return st;
    }
    if (st != MD_ERR_NOT_PAIRED) {
        return st;
    }

    st = md_identity_generate(out_id);
    if (st != MD_OK) {
        return st;
    }
    return md_identity_save(file_path, out_id);
}
