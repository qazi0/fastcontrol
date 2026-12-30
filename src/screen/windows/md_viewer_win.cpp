/*
 * fastcontrol: Native Windows Full-Screen Remote Desktop Viewer
 * Zero-copy D3D11 + Media Foundation Hardware MFT Decoder + DXGI Flip-Model SwapChain
 * Cross-platform Windows-to-Mac and Windows-to-Windows support.
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_5.h>
#include <dwmapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>
#include <initguid.h>
#include <codecapi.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

#include "md_win_internal.h"
#include "screen/md_input.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"
#include "screen/md_wire.h"
#include "types.h"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

/* =========================================================================
 * Shared SPKI SHA-256 Pin Verification (Matches src/tls.c Byte-For-Byte)
 * ========================================================================= */

static bool normalize_pin_hex64(const char *in, char out[65]) {
    if (!in || !out) return false;
    if (std::strlen(in) != 64u) return false;
    for (size_t i = 0u; i < 64u; ++i) {
        char c = in[i];
        if (c >= '0' && c <= '9') out[i] = c;
        else if (c >= 'a' && c <= 'f') out[i] = c;
        else if (c >= 'A' && c <= 'F') out[i] = (char)(c - 'A' + 'a');
        else return false;
    }
    out[64] = '\0';
    return true;
}

static bool compute_x509_spki_hex(X509 *cert, char out_pin[65]) {
    if (!cert || !out_pin) return false;
    X509_PUBKEY *pubkey = X509_get_X509_PUBKEY(cert);
    if (!pubkey) return false;
    unsigned char *der = nullptr;
    int der_len = i2d_X509_PUBKEY(pubkey, &der);
    if (der_len <= 0 || !der) return false;
    unsigned char digest[32];
    unsigned int dlen = 0u;
    int ok = EVP_Digest(der, (size_t)der_len, digest, &dlen, EVP_sha256(), nullptr);
    OPENSSL_free(der);
    if (ok != 1 || dlen != 32u) return false;
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0u; i < 32u; ++i) {
        out_pin[i * 2u] = kHex[(digest[i] >> 4u) & 0x0Fu];
        out_pin[i * 2u + 1u] = kHex[digest[i] & 0x0Fu];
    }
    out_pin[64] = '\0';
    return true;
}

bool fc_win_cert_der_spki_pin(const uint8_t *cert_der, size_t cert_der_len, char out_pin_hex[65]) {
    if (!cert_der || cert_der_len == 0u || !out_pin_hex) return false;
    out_pin_hex[0] = '\0';
    const unsigned char *p = (const unsigned char *)cert_der;
    X509 *cert = d2i_X509(nullptr, &p, (long)cert_der_len);
    if (!cert) return false;
    bool ok = compute_x509_spki_hex(cert, out_pin_hex);
    X509_free(cert);
    return ok;
}

bool fc_win_cert_der_matches_spki_pin(const uint8_t *cert_der,
                                      size_t cert_der_len,
                                      const char *expected_pin_hex) {
    if (!cert_der || cert_der_len == 0u || !expected_pin_hex) return false;
    char want[65];
    if (!normalize_pin_hex64(expected_pin_hex, want)) return false;
    char actual[65];
    if (!fc_win_cert_der_spki_pin(cert_der, cert_der_len, actual)) return false;
    return constant_time_eq(actual, 64u, want, 64u);
}

bool fc_win_pem_file_spki_pin(const char *cert_pem_path, char out_pin_hex[65]) {
    if (!cert_pem_path || !cert_pem_path[0] || !out_pin_hex) return false;
    out_pin_hex[0] = '\0';
    FILE *fp = std::fopen(cert_pem_path, "rb");
    if (!fp) return false;
    X509 *cert = PEM_read_X509(fp, nullptr, nullptr, nullptr);
    std::fclose(fp);
    if (!cert) return false;
    bool ok = compute_x509_spki_hex(cert, out_pin_hex);
    X509_free(cert);
    return ok;
}

/* =========================================================================
 * Shared UTF-8 <-> UTF-16 & SPKI-Pinned WinHTTP Client
 * ========================================================================= */

static std::wstring utf8_to_wide(const std::string &s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0u, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    (void)MultiByteToWideChar(CP_UTF8, 0u, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static std::string wide_to_utf8(const wchar_t *w, int wlen = -1) {
    if (!w || wlen == 0) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0u, w, wlen, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out((size_t)n, '\0');
    (void)WideCharToMultiByte(CP_UTF8, 0u, w, wlen, out.data(), n, nullptr, nullptr);
    if (wlen < 0 && !out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

struct WinHttpPinContext {
    char expected_pin[65];
    char peer_pin[65];
    bool allow_exchange;
    bool pin_checked;
    bool pin_mismatch;
};

static void CALLBACK winhttp_pin_callback(HINTERNET hInternet,
                                          DWORD_PTR dwContext,
                                          DWORD dwInternetStatus,
                                          LPVOID lpvStatusInformation,
                                          DWORD dwStatusInformationLength) {
    (void)lpvStatusInformation;
    (void)dwStatusInformationLength;
    if (dwInternetStatus != WINHTTP_CALLBACK_STATUS_SENDING_REQUEST) return;
    WinHttpPinContext *ctx = reinterpret_cast<WinHttpPinContext *>(dwContext);
    if (!ctx || ctx->pin_checked) return;

    PCCERT_CONTEXT cert_ctx = nullptr;
    DWORD sz = sizeof(cert_ctx);
    if (!WinHttpQueryOption(hInternet, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &cert_ctx, &sz) || !cert_ctx) {
        return;
    }
    ctx->pin_checked = true;
    bool got = fc_win_cert_der_spki_pin(cert_ctx->pbCertEncoded, (size_t)cert_ctx->cbCertEncoded, ctx->peer_pin);
    CertFreeCertificateContext(cert_ctx);

    if (ctx->expected_pin[0] != '\0') {
        if (!got || !constant_time_eq(ctx->peer_pin, 64u, ctx->expected_pin, 64u)) {
            ctx->pin_mismatch = true;
            WinHttpCloseHandle(hInternet);
        }
    } else if (!ctx->allow_exchange && !got) {
        ctx->pin_mismatch = true;
    }
}

bool fc_win_http_request_sync(const std::string &url_str,
                              const std::string &method,
                              const std::vector<std::pair<std::string, std::string>> &headers,
                              const uint8_t *body,
                              size_t body_len,
                              const char *expected_pin_hex,
                              bool allow_pin_exchange,
                              uint32_t timeout_ms,
                              int *out_status,
                              std::vector<std::pair<std::string, std::string>> *out_headers,
                              std::string *out_body,
                              char out_peer_pin[65],
                              std::string *out_error) {
    if (out_status) *out_status = 0;
    if (out_headers) out_headers->clear();
    if (out_body) out_body->clear();
    if (out_peer_pin) out_peer_pin[0] = '\0';
    if (out_error) out_error->clear();

    std::wstring wurl = utf8_to_wide(url_str);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host_buf[256]{};
    wchar_t path_buf[2048]{};
    uc.lpszHostName = host_buf;
    uc.dwHostNameLength = (DWORD)(sizeof(host_buf) / sizeof(host_buf[0]));
    uc.lpszUrlPath = path_buf;
    uc.dwUrlPathLength = (DWORD)(sizeof(path_buf) / sizeof(path_buf[0]));

    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0u, &uc)) {
        if (out_error) *out_error = "Invalid Host URL";
        return false;
    }

    bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    HINTERNET hSession = WinHttpOpen(L"FastControl/1.0",
                                     WINHTTP_ACCESS_TYPE_NO_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS,
                                     0u);
    if (!hSession) {
        if (out_error) *out_error = "WinHttpOpen Failed";
        return false;
    }
    WinHttpSetTimeouts(hSession, (int)timeout_ms, (int)timeout_ms, (int)timeout_ms, (int)timeout_ms);

    HINTERNET hConnect = WinHttpConnect(hSession, host_buf, uc.nPort, 0u);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        if (out_error) *out_error = "Could Not Connect To Host";
        return false;
    }

    std::wstring wmethod = utf8_to_wide(method.empty() ? "GET" : method);
    std::wstring wpath = path_buf[0] ? std::wstring(path_buf) : std::wstring(L"/");
    HINTERNET hRequest = WinHttpOpenRequest(hConnect,
                                            wmethod.c_str(),
                                            wpath.c_str(),
                                            nullptr,
                                            WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            is_https ? WINHTTP_FLAG_SECURE : 0u);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        if (out_error) *out_error = "WinHttpOpenRequest Failed";
        return false;
    }

    WinHttpPinContext pin_ctx{};
    bool custom_tls = false;
    if (is_https && ((expected_pin_hex && std::strlen(expected_pin_hex) == 64u) || allow_pin_exchange)) {
        if (expected_pin_hex && std::strlen(expected_pin_hex) == 64u) {
            (void)normalize_pin_hex64(expected_pin_hex, pin_ctx.expected_pin);
        }
        pin_ctx.allow_exchange = allow_pin_exchange;
        DWORD sec_flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                          SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                          SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
        WinHttpSetOption(hRequest, WINHTTP_OPTION_SECURITY_FLAGS, &sec_flags, sizeof(sec_flags));
        WinHttpSetStatusCallback(hRequest, winhttp_pin_callback,
                                 WINHTTP_CALLBACK_FLAG_SEND_REQUEST, 0u);
        custom_tls = true;
    }

    for (const auto &kv : headers) {
        std::wstring line = utf8_to_wide(kv.first + ": " + kv.second + "\r\n");
        WinHttpAddRequestHeaders(hRequest, line.c_str(), (DWORD)line.size(),
                                 WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
    }

    BOOL sent = WinHttpSendRequest(hRequest,
                                   WINHTTP_NO_ADDITIONAL_HEADERS,
                                   0u,
                                   (body && body_len > 0u) ? (LPVOID)body : WINHTTP_NO_REQUEST_DATA,
                                   (DWORD)body_len,
                                   (DWORD)body_len,
                                   custom_tls ? (DWORD_PTR)&pin_ctx : 0u);
    if (pin_ctx.pin_mismatch) {
        /* Handle already closed by callback on pin mismatch. */
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        if (out_error) *out_error = "TLS Certificate Pin Mismatch";
        return false;
    }
    if (!sent || !WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        if (out_error) {
            char ebuf[128];
            std::snprintf(ebuf, sizeof(ebuf), "HTTP Request Failed (%lu)", (unsigned long)err);
            *out_error = ebuf;
        }
        return false;
    }

    if (is_https && custom_tls && !pin_ctx.pin_checked) {
        /* Fallback cert check if WinHTTP cached session without sending callback. */
        PCCERT_CONTEXT cert_ctx = nullptr;
        DWORD csz = sizeof(cert_ctx);
        if (WinHttpQueryOption(hRequest, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &cert_ctx, &csz) && cert_ctx) {
            (void)fc_win_cert_der_spki_pin(cert_ctx->pbCertEncoded, (size_t)cert_ctx->cbCertEncoded, pin_ctx.peer_pin);
            CertFreeCertificateContext(cert_ctx);
        }
        if (pin_ctx.expected_pin[0] != '\0' &&
            !constant_time_eq(pin_ctx.peer_pin, 64u, pin_ctx.expected_pin, 64u)) {
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            if (out_error) *out_error = "TLS Certificate Pin Mismatch";
            return false;
        }
    }
    if (out_peer_pin && pin_ctx.peer_pin[0] != '\0') {
        std::memcpy(out_peer_pin, pin_ctx.peer_pin, 65u);
    }

    DWORD status_code = 0u;
    DWORD sc_sz = sizeof(status_code);
    (void)WinHttpQueryHeaders(hRequest,
                              WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX,
                              &status_code,
                              &sc_sz,
                              WINHTTP_NO_HEADER_INDEX);
    if (out_status) *out_status = (int)status_code;

    if (out_headers) {
        DWORD raw_sz = 0u;
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                            WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &raw_sz, WINHTTP_NO_HEADER_INDEX);
        if (raw_sz > 0u && raw_sz < 65536u) {
            std::wstring raw_hdrs(raw_sz / sizeof(wchar_t) + 1u, L'\0');
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                    WINHTTP_HEADER_NAME_BY_INDEX, raw_hdrs.data(), &raw_sz,
                                    WINHTTP_NO_HEADER_INDEX)) {
                std::string hs = wide_to_utf8(raw_hdrs.c_str());
                size_t pos = 0u;
                bool first = true;
                while (pos < hs.size()) {
                    size_t eol = hs.find("\r\n", pos);
                    if (eol == std::string::npos) eol = hs.size();
                    if (!first && eol > pos) {
                        size_t colon = hs.find(':', pos);
                        if (colon != std::string::npos && colon < eol) {
                            std::string k = hs.substr(pos, colon - pos);
                            size_t vs = colon + 1u;
                            while (vs < eol && (hs[vs] == ' ' || hs[vs] == '\t')) vs++;
                            std::string v = hs.substr(vs, eol - vs);
                            out_headers->push_back({k, v});
                        }
                    }
                    first = false;
                    pos = eol + 2u;
                }
            }
        }
    }

    if (out_body) {
        for (;;) {
            DWORD avail = 0u;
            if (!WinHttpQueryDataAvailable(hRequest, &avail) || avail == 0u) break;
            if (out_body->size() + avail > 16u * 1024u * 1024u) break;
            size_t old_sz = out_body->size();
            out_body->resize(old_sz + avail);
            DWORD read_n = 0u;
            if (!WinHttpReadData(hRequest, out_body->data() + old_sz, avail, &read_n) || read_n == 0u) {
                out_body->resize(old_sz);
                break;
            }
            out_body->resize(old_sz + read_n);
        }
    }

    if (custom_tls) {
        WinHttpSetStatusCallback(hRequest, nullptr, 0u, 0u);
    }
    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return true;
}

/* =========================================================================
 * Geometry, Win32 VK -> macOS kVK Keymap, And Cross-Platform Swap Ctrl/Cmd
 * ========================================================================= */

void fc_win_viewer_compute_video_rect(double view_w,
                                      double view_h,
                                      uint16_t video_w,
                                      uint16_t video_h,
                                      double *out_x,
                                      double *out_y,
                                      double *out_w,
                                      double *out_h) {
    if (view_w <= 0.0 || view_h <= 0.0) {
        if (out_x) *out_x = 0.0;
        if (out_y) *out_y = 0.0;
        if (out_w) *out_w = 0.0;
        if (out_h) *out_h = 0.0;
        return;
    }
    double vw = (video_w > 0u) ? (double)video_w : view_w;
    double vh = (video_h > 0u) ? (double)video_h : view_h;
    double view_aspect = view_w / view_h;
    double vid_aspect = vw / vh;
    double rw = view_w;
    double rh = view_h;
    if (vid_aspect > view_aspect) {
        rh = view_w / vid_aspect;
    } else {
        rw = view_h * vid_aspect;
    }
    double rx = (view_w - rw) * 0.5;
    double ry = (view_h - rh) * 0.5;
    if (out_x) *out_x = rx;
    if (out_y) *out_y = ry;
    if (out_w) *out_w = rw;
    if (out_h) *out_h = rh;
}

bool fc_win_viewer_map_point(double px,
                             double py_top_down,
                             double rx,
                             double ry,
                             double rw,
                             double rh,
                             int32_t *out_nx,
                             int32_t *out_ny) {
    if (rw <= 1.0 || rh <= 1.0) {
        if (out_nx) *out_nx = 0;
        if (out_ny) *out_ny = 0;
        return false;
    }
    bool inside = (px >= rx && px <= rx + rw && py_top_down >= ry && py_top_down <= ry + rh);
    double nx = (px - rx) / rw;
    double ny = (py_top_down - ry) / rh;
    nx = std::max(0.0, std::min(nx, 1.0));
    ny = std::max(0.0, std::min(ny, 1.0));
    if (out_nx) *out_nx = (int32_t)std::llround(nx * 65535.0);
    if (out_ny) *out_ny = (int32_t)std::llround(ny * 65535.0);
    return inside;
}

bool fc_win_vk_to_mac_keycode(uint32_t vk, uint32_t scan_and_flags, uint16_t *out_mac_kc) {
    if (!out_mac_kc) return false;
    bool ext = ((scan_and_flags & (1u << 24)) != 0u);
    uint32_t sc = (scan_and_flags >> 16) & 0xFFu;
    if (vk == VK_SHIFT) {
        vk = (MapVirtualKeyW(sc, MAPVK_VSC_TO_VK_EX) == VK_RSHIFT) ? VK_RSHIFT : VK_LSHIFT;
    } else if (vk == VK_CONTROL) {
        vk = ext ? VK_RCONTROL : VK_LCONTROL;
    } else if (vk == VK_MENU) {
        vk = ext ? VK_RMENU : VK_LMENU;
    }

    uint16_t kc = 0xFFFFu;
    switch (vk) {
        case 'A': kc = 0x00u; break;
        case 'S': kc = 0x01u; break;
        case 'D': kc = 0x02u; break;
        case 'F': kc = 0x03u; break;
        case 'H': kc = 0x04u; break;
        case 'G': kc = 0x05u; break;
        case 'Z': kc = 0x06u; break;
        case 'X': kc = 0x07u; break;
        case 'C': kc = 0x08u; break;
        case 'V': kc = 0x09u; break;
        case 'B': kc = 0x0Bu; break;
        case 'Q': kc = 0x0Cu; break;
        case 'W': kc = 0x0Du; break;
        case 'E': kc = 0x0Eu; break;
        case 'R': kc = 0x0Fu; break;
        case 'Y': kc = 0x10u; break;
        case 'T': kc = 0x11u; break;
        case '1': kc = 0x12u; break;
        case '2': kc = 0x13u; break;
        case '3': kc = 0x14u; break;
        case '4': kc = 0x15u; break;
        case '6': kc = 0x16u; break;
        case '5': kc = 0x17u; break;
        case VK_OEM_PLUS: kc = 0x18u; break;
        case '9': kc = 0x19u; break;
        case '7': kc = 0x1Au; break;
        case VK_OEM_MINUS: kc = 0x1Bu; break;
        case '8': kc = 0x1Cu; break;
        case '0': kc = 0x1Du; break;
        case VK_OEM_6: kc = 0x1Eu; break;
        case 'O': kc = 0x1Fu; break;
        case 'U': kc = 0x20u; break;
        case VK_OEM_4: kc = 0x21u; break;
        case 'I': kc = 0x22u; break;
        case 'P': kc = 0x23u; break;
        case VK_RETURN: kc = ext ? 0x4Cu : 0x24u; break;
        case 'L': kc = 0x25u; break;
        case 'J': kc = 0x26u; break;
        case VK_OEM_7: kc = 0x27u; break;
        case 'K': kc = 0x28u; break;
        case VK_OEM_1: kc = 0x29u; break;
        case VK_OEM_5: kc = 0x2Au; break;
        case VK_OEM_COMMA: kc = 0x2Bu; break;
        case VK_OEM_2: kc = 0x2Cu; break;
        case 'N': kc = 0x2Du; break;
        case 'M': kc = 0x2Eu; break;
        case VK_OEM_PERIOD: kc = 0x2Fu; break;
        case VK_TAB: kc = 0x30u; break;
        case VK_SPACE: kc = 0x31u; break;
        case VK_OEM_3: kc = 0x32u; break;
        case VK_BACK: kc = 0x33u; break;
        case VK_ESCAPE: kc = 0x35u; break;
        case VK_RWIN: kc = 0x36u; break;
        case VK_LWIN: kc = 0x37u; break;
        case VK_LSHIFT: kc = 0x38u; break;
        case VK_CAPITAL: kc = 0x39u; break;
        case VK_LMENU: kc = 0x3Au; break;
        case VK_LCONTROL: kc = 0x3Bu; break;
        case VK_RSHIFT: kc = 0x3Cu; break;
        case VK_RMENU: kc = 0x3Du; break;
        case VK_RCONTROL: kc = 0x3Eu; break;
        case VK_DECIMAL: kc = 0x41u; break;
        case VK_MULTIPLY: kc = 0x43u; break;
        case VK_ADD: kc = 0x45u; break;
        case VK_NUMLOCK: kc = 0x47u; break;
        case VK_DIVIDE: kc = 0x4Bu; break;
        case VK_SUBTRACT: kc = 0x4Eu; break;
        case VK_NUMPAD0: kc = 0x52u; break;
        case VK_NUMPAD1: kc = 0x53u; break;
        case VK_NUMPAD2: kc = 0x54u; break;
        case VK_NUMPAD3: kc = 0x55u; break;
        case VK_NUMPAD4: kc = 0x56u; break;
        case VK_NUMPAD5: kc = 0x57u; break;
        case VK_NUMPAD6: kc = 0x58u; break;
        case VK_NUMPAD7: kc = 0x59u; break;
        case VK_NUMPAD8: kc = 0x5Bu; break;
        case VK_NUMPAD9: kc = 0x5Cu; break;
        case VK_F5: kc = 0x60u; break;
        case VK_F6: kc = 0x61u; break;
        case VK_F7: kc = 0x62u; break;
        case VK_F3: kc = 0x63u; break;
        case VK_F8: kc = 0x64u; break;
        case VK_F9: kc = 0x65u; break;
        case VK_F11: kc = 0x67u; break;
        case VK_F10: kc = 0x6Du; break;
        case VK_F12: kc = 0x6Fu; break;
        case VK_HOME: kc = 0x73u; break;
        case VK_PRIOR: kc = 0x74u; break;
        case VK_DELETE: kc = 0x75u; break;
        case VK_F4: kc = 0x76u; break;
        case VK_END: kc = 0x77u; break;
        case VK_F2: kc = 0x78u; break;
        case VK_NEXT: kc = 0x79u; break;
        case VK_F1: kc = 0x7Au; break;
        case VK_LEFT: kc = 0x7Bu; break;
        case VK_RIGHT: kc = 0x7Cu; break;
        case VK_DOWN: kc = 0x7Du; break;
        case VK_UP: kc = 0x7Eu; break;
        default: return false;
    }
    *out_mac_kc = kc;
    return true;
}

void fc_win_viewer_translate_key(uint16_t in_keycode,
                                 uint8_t in_modifiers,
                                 bool swap_ctrl_cmd,
                                 uint16_t *out_keycode,
                                 uint8_t *out_modifiers) {
    uint16_t kc = in_keycode;
    uint8_t mods = in_modifiers;
    if (swap_ctrl_cmd) {
        if (kc == 0x3Bu) kc = 0x37u;      /* kVK_Control <-> kVK_Command */
        else if (kc == 0x3Eu) kc = 0x36u; /* kVK_RightControl <-> kVK_RightCommand */
        else if (kc == 0x37u) kc = 0x3Bu;
        else if (kc == 0x36u) kc = 0x3Eu;
        bool has_ctrl = (mods & MD_MOD_CTRL) != 0u;
        bool has_cmd = (mods & MD_MOD_CMD) != 0u;
        mods &= (uint8_t)~(MD_MOD_CTRL | MD_MOD_CMD);
        if (has_ctrl) mods |= MD_MOD_CMD;
        if (has_cmd) mods |= MD_MOD_CTRL;
    }
    if (out_keycode) *out_keycode = kc;
    if (out_modifiers) *out_modifiers = mods;
}

static uint8_t current_win_modifiers(void) {
    uint8_t mods = 0u;
    if (GetKeyState(VK_SHIFT) & 0x8000) mods |= MD_MOD_SHIFT;
    if (GetKeyState(VK_CONTROL) & 0x8000) mods |= MD_MOD_CTRL;
    if (GetKeyState(VK_MENU) & 0x8000) mods |= MD_MOD_OPT;
    if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) mods |= MD_MOD_CMD;
    return mods;
}

/* =========================================================================
 * Hardware Media Foundation Video Decoder (D3D11VA / DXVA Zero-Copy)
 * ========================================================================= */

static bool mf_ensure_started(void) {
    static std::atomic<bool> started{false};
    if (!started.load(std::memory_order_acquire)) {
        if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
            started.store(true, std::memory_order_release);
        }
    }
    return started.load(std::memory_order_acquire);
}

bool fc_win_decoder_supports_codec(MdVideoCodec codec) {
    if (codec != MD_CODEC_HEVC && codec != MD_CODEC_H264) return false;
    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (!mf_ensure_started()) return false;

    MFT_REGISTER_TYPE_INFO in_type{};
    in_type.guidMajorType = MFMediaType_Video;
    in_type.guidSubtype = (codec == MD_CODEC_HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264;

    MFT_REGISTER_TYPE_INFO out_type{};
    out_type.guidMajorType = MFMediaType_Video;
    out_type.guidSubtype = MFVideoFormat_NV12;

    IMFActivate **activates = nullptr;
    UINT32 count = 0u;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                           MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                           &in_type,
                           &out_type,
                           &activates,
                           &count);
    bool ok = (SUCCEEDED(hr) && count > 0u);
    if (activates) {
        for (UINT32 i = 0u; i < count; ++i) {
            if (activates[i]) activates[i]->Release();
        }
        CoTaskMemFree(activates);
    }
    return ok;
}

class FcWinMftDecoder {
public:
    FcWinMftDecoder() = default;
    ~FcWinMftDecoder() { reset(); }

    void reset() {
        if (mft_) {
            (void)mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0u);
            (void)mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0u);
            mft_->Release();
            mft_ = nullptr;
        }
        if (dxgi_mgr_) {
            dxgi_mgr_->Release();
            dxgi_mgr_ = nullptr;
        }
        codec_ = (MdVideoCodec)0;
        width_ = 0u;
        height_ = 0u;
        hw_accelerated_ = false;
        out_provides_samples_ = false;
        out_buf_size_ = 0u;
    }

    bool init(ID3D11Device *device, MdVideoCodec codec, uint16_t init_w, uint16_t init_h) {
        reset();
        if (!mf_ensure_started()) return false;
        if (codec != MD_CODEC_H264 && codec != MD_CODEC_HEVC) return false;

        MFT_REGISTER_TYPE_INFO in_info{};
        in_info.guidMajorType = MFMediaType_Video;
        in_info.guidSubtype = (codec == MD_CODEC_HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264;
        MFT_REGISTER_TYPE_INFO out_info{};
        out_info.guidMajorType = MFMediaType_Video;
        out_info.guidSubtype = MFVideoFormat_NV12;

        IMFActivate **activates = nullptr;
        UINT32 count = 0u;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                               MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                               &in_info,
                               &out_info,
                               &activates,
                               &count);
        if (FAILED(hr) || count == 0u || !activates) {
            if (activates) CoTaskMemFree(activates);
            return false;
        }

        IMFTransform *mft = nullptr;
        for (UINT32 i = 0u; i < count; ++i) {
            if (!activates[i]) continue;
            if (SUCCEEDED(activates[i]->ActivateObject(IID_PPV_ARGS(&mft))) && mft) {
                break;
            }
        }
        for (UINT32 i = 0u; i < count; ++i) {
            if (activates[i]) activates[i]->Release();
        }
        CoTaskMemFree(activates);
        if (!mft) return false;

        IMFAttributes *attrs = nullptr;
        if (SUCCEEDED(mft->GetAttributes(&attrs)) && attrs) {
            (void)attrs->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
            (void)attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            UINT32 d3d11_aware = 0u;
            if (device && SUCCEEDED(attrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11_aware)) && d3d11_aware != 0u) {
                UINT reset_tok = 0u;
                IMFDXGIDeviceManager *mgr = nullptr;
                if (SUCCEEDED(MFCreateDXGIDeviceManager(&reset_tok, &mgr)) && mgr) {
                    if (SUCCEEDED(mgr->ResetDevice(device, reset_tok)) &&
                        SUCCEEDED(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                      reinterpret_cast<ULONG_PTR>(mgr)))) {
                        dxgi_mgr_ = mgr;
                        hw_accelerated_ = true;
                    } else {
                        mgr->Release();
                    }
                }
            }
            attrs->Release();
        }

        ICodecAPI *codec_api = nullptr;
        if (SUCCEEDED(mft->QueryInterface(IID_PPV_ARGS(&codec_api))) && codec_api) {
            VARIANT v{};
            v.vt = VT_BOOL;
            v.boolVal = VARIANT_TRUE;
            (void)codec_api->SetValue(&CODECAPI_AVLowLatencyMode, &v);
            codec_api->Release();
        }

        IMFMediaType *in_type = nullptr;
        if (FAILED(MFCreateMediaType(&in_type)) || !in_type) {
            mft->Release();
            reset();
            return false;
        }
        (void)in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        (void)in_type->SetGUID(MF_MT_SUBTYPE,
                               (codec == MD_CODEC_HEVC) ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        (void)MFSetAttributeSize(in_type, MF_MT_FRAME_SIZE, init_w ? init_w : 1920u, init_h ? init_h : 1080u);
        (void)in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        hr = mft->SetInputType(0u, in_type, 0u);
        in_type->Release();
        if (FAILED(hr)) {
            mft->Release();
            reset();
            return false;
        }

        mft_ = mft;
        codec_ = codec;
        width_ = init_w;
        height_ = init_h;

        if (!configureOutputType()) {
            reset();
            return false;
        }

        (void)mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0u);
        (void)mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0u);
        return true;
    }

    bool configureOutputType() {
        if (!mft_) return false;
        for (DWORD idx = 0u; idx < 32u; ++idx) {
            IMFMediaType *mt = nullptr;
            HRESULT hr = mft_->GetOutputAvailableType(0u, idx, &mt);
            if (FAILED(hr) || !mt) break;
            GUID sub{};
            bool is_nv12 = SUCCEEDED(mt->GetGUID(MF_MT_SUBTYPE, &sub)) && (sub == MFVideoFormat_NV12);
            if (is_nv12) {
                if (SUCCEEDED(mft_->SetOutputType(0u, mt, 0u))) {
                    UINT32 w = 0u, h = 0u;
                    if (SUCCEEDED(MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &w, &h)) && w > 0u && h > 0u) {
                        width_ = (uint16_t)std::min<UINT32>(w, 65535u);
                        height_ = (uint16_t)std::min<UINT32>(h, 65535u);
                    }
                    MFT_OUTPUT_STREAM_INFO osi{};
                    if (SUCCEEDED(mft_->GetOutputStreamInfo(0u, &osi))) {
                        out_provides_samples_ = ((osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0u) ||
                                                ((osi.dwFlags & MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES) != 0u);
                        out_buf_size_ = osi.cbSize;
                    }
                    mt->Release();
                    return true;
                }
            }
            mt->Release();
        }
        return false;
    }

    /* Decodes one Annex-B frame and returns an AddRef'd IMFSample if output is ready. */
    IMFSample *decode(const uint8_t *annexb, size_t len, uint64_t pts_us) {
        if (!mft_ || !annexb || len < 5u) return nullptr;

        IMFMediaBuffer *in_buf = nullptr;
        if (FAILED(MFCreateMemoryBuffer((DWORD)len, &in_buf)) || !in_buf) return nullptr;
        BYTE *dst = nullptr;
        if (SUCCEEDED(in_buf->Lock(&dst, nullptr, nullptr)) && dst) {
            std::memcpy(dst, annexb, len);
            (void)in_buf->Unlock();
            (void)in_buf->SetCurrentLength((DWORD)len);
        } else {
            in_buf->Release();
            return nullptr;
        }

        IMFSample *in_sample = nullptr;
        if (FAILED(MFCreateSample(&in_sample)) || !in_sample) {
            in_buf->Release();
            return nullptr;
        }
        (void)in_sample->AddBuffer(in_buf);
        in_buf->Release();
        (void)in_sample->SetSampleTime((LONGLONG)(pts_us * 10ULL));

        HRESULT hr = mft_->ProcessInput(0u, in_sample, 0u);
        in_sample->Release();
        if (FAILED(hr) && hr != MF_E_NOTACCEPTING) {
            return nullptr;
        }

        IMFSample *latest = nullptr;
        for (int tries = 0; tries < 4; ++tries) {
            MFT_OUTPUT_DATA_BUFFER odb{};
            odb.dwStreamID = 0u;
            IMFSample *alloc_sample = nullptr;
            if (!out_provides_samples_) {
                if (SUCCEEDED(MFCreateSample(&alloc_sample)) && alloc_sample) {
                    DWORD bsz = out_buf_size_ ? out_buf_size_ : ((DWORD)width_ * (DWORD)height_ * 3u / 2u + 4096u);
                    IMFMediaBuffer *ob = nullptr;
                    if (SUCCEEDED(MFCreateMemoryBuffer(bsz, &ob)) && ob) {
                        (void)alloc_sample->AddBuffer(ob);
                        ob->Release();
                    }
                    odb.pSample = alloc_sample;
                }
            }

            DWORD status = 0u;
            hr = mft_->ProcessOutput(0u, 1u, &odb, &status);
            if (odb.pEvents) odb.pEvents->Release();

            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (alloc_sample) alloc_sample->Release();
                if (!configureOutputType()) break;
                continue;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (alloc_sample) alloc_sample->Release();
                break;
            }
            if (SUCCEEDED(hr) && odb.pSample) {
                if (latest) latest->Release();
                latest = odb.pSample; /* takes ownership */
                continue;
            }
            if (alloc_sample) alloc_sample->Release();
            break;
        }
        return latest;
    }

    uint16_t width() const { return width_; }
    uint16_t height() const { return height_; }
    bool hardwareAccelerated() const { return hw_accelerated_; }
    MdVideoCodec codec() const { return codec_; }

private:
    IMFTransform *mft_ = nullptr;
    IMFDXGIDeviceManager *dxgi_mgr_ = nullptr;
    MdVideoCodec codec_ = (MdVideoCodec)0;
    uint16_t width_ = 0u;
    uint16_t height_ = 0u;
    bool hw_accelerated_ = false;
    bool out_provides_samples_ = false;
    DWORD out_buf_size_ = 0u;
};

/* =========================================================================
 * Headless Test Decoder Wrapper (Proves Hardware D3D11VA Decode In Tests)
 * ========================================================================= */

struct FcWinTestDecoder {
    ID3D11Device *device;
    ID3D11DeviceContext *ctx;
    ID3D11Texture2D *staging;
    UINT staging_w;
    UINT staging_h;
    FcWinMftDecoder dec;
    MdVideoCodec codec;
};

MdStatus fc_win_test_decoder_create(MdVideoCodec codec, FcWinTestDecoder **out_dec) {
    if (!out_dec || (codec != MD_CODEC_H264 && codec != MD_CODEC_HEVC)) return MD_ERR_INVALID_ARG;
    *out_dec = nullptr;
    (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    FcWinTestDecoder *td = new FcWinTestDecoder();
    td->device = nullptr;
    td->ctx = nullptr;
    td->staging = nullptr;
    td->staging_w = 0u;
    td->staging_h = 0u;
    td->codec = codec;

    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   &fl, 1u, D3D11_SDK_VERSION, &td->device, nullptr, &td->ctx);
    if (SUCCEEDED(hr) && td->device) {
        ID3D10Multithread *mt = nullptr;
        if (SUCCEEDED(td->device->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }
    }

    if (!td->dec.init(td->device, codec, 1920u, 1080u)) {
        if (td->ctx) td->ctx->Release();
        if (td->device) td->device->Release();
        delete td;
        return MD_ERR_UNSUPPORTED;
    }

    *out_dec = td;
    return MD_OK;
}

MdStatus fc_win_test_decoder_decode(FcWinTestDecoder *td,
                                    const uint8_t *annexb,
                                    size_t len,
                                    uint64_t pts_us,
                                    FcWinDecodedInfo *out_info) {
    if (!td || !annexb || len < 5u || !out_info) return MD_ERR_INVALID_ARG;
    std::memset(out_info, 0, sizeof(*out_info));

    uint64_t t0 = md_now_us();
    IMFSample *sample = td->dec.decode(annexb, len, pts_us);
    uint64_t t1 = md_now_us();
    if (!sample) return MD_OK; /* buffering / parameter-set-only NALU */

    out_info->decoded = true;
    out_info->hardware_accelerated = td->dec.hardwareAccelerated();
    out_info->width = td->dec.width();
    out_info->height = td->dec.height();
    out_info->decode_us = (t1 >= t0) ? (uint32_t)(t1 - t0) : 0u;

    IMFMediaBuffer *buf = nullptr;
    if (SUCCEEDED(sample->GetBufferByIndex(0u, &buf)) && buf) {
        IMFDXGIBuffer *dxgi_buf = nullptr;
        if (SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(&dxgi_buf))) && dxgi_buf) {
            ID3D11Texture2D *tex = nullptr;
            UINT subres = 0u;
            if (SUCCEEDED(dxgi_buf->GetResource(IID_PPV_ARGS(&tex))) && tex) {
                (void)dxgi_buf->GetSubresourceIndex(&subres);
                D3D11_TEXTURE2D_DESC desc{};
                tex->GetDesc(&desc);
                if (!td->staging || td->staging_w != desc.Width || td->staging_h != desc.Height) {
                    if (td->staging) { td->staging->Release(); td->staging = nullptr; }
                    D3D11_TEXTURE2D_DESC sdesc = desc;
                    sdesc.ArraySize = 1u;
                    sdesc.MipLevels = 1u;
                    sdesc.BindFlags = 0u;
                    sdesc.MiscFlags = 0u;
                    sdesc.Usage = D3D11_USAGE_STAGING;
                    sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    if (SUCCEEDED(td->device->CreateTexture2D(&sdesc, nullptr, &td->staging))) {
                        td->staging_w = desc.Width;
                        td->staging_h = desc.Height;
                    }
                }
                if (td->staging && td->ctx) {
                    td->ctx->CopySubresourceRegion(td->staging, 0u, 0u, 0u, 0u, tex, subres, nullptr);
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    if (SUCCEEDED(td->ctx->Map(td->staging, 0u, D3D11_MAP_READ, 0u, &mapped))) {
                        uint64_t sum = 0u;
                        const uint8_t *p = (const uint8_t *)mapped.pData;
                        for (UINT row = 0u; row < desc.Height; row += 16u) {
                            const uint8_t *line = p + (size_t)row * mapped.RowPitch;
                            for (UINT col = 0u; col < desc.Width; col += 16u) {
                                sum += line[col];
                            }
                        }
                        out_info->luma_checksum = sum;
                        td->ctx->Unmap(td->staging, 0u);
                    }
                }
                tex->Release();
            }
            dxgi_buf->Release();
        } else {
            BYTE *ptr = nullptr;
            DWORD cur = 0u;
            if (SUCCEEDED(buf->Lock(&ptr, nullptr, &cur)) && ptr && cur > 0u) {
                uint64_t sum = 0u;
                for (DWORD i = 0u; i < cur; i += 256u) sum += ptr[i];
                out_info->luma_checksum = sum;
                (void)buf->Unlock();
            }
        }
        buf->Release();
    }
    sample->Release();
    return MD_OK;
}

void fc_win_test_decoder_destroy(FcWinTestDecoder *td) {
    if (!td) return;
    td->dec.reset();
    if (td->staging) td->staging->Release();
    if (td->ctx) td->ctx->Release();
    if (td->device) td->device->Release();
    delete td;
}

/* =========================================================================
 * UI-Independent Viewer Session Core (Bootstrap + md_transport_client)
 * ========================================================================= */

static bool is_tailscale_ip_str(const char *host) {
    if (!host || !host[0]) return false;
    struct in_addr v4{};
    if (inet_pton(AF_INET, host, &v4) == 1) {
        return (ntohl(v4.s_addr) & 0xFFC00000u) == 0x64400000u;
    }
    return std::strstr(host, ".ts.net") != nullptr;
}

static bool is_loopback_host_str(const char *host) {
    if (!host || !host[0]) return false;
    if (std::strcmp(host, "localhost") == 0 || std::strcmp(host, "::1") == 0) return true;
    struct in_addr v4{};
    if (inet_pton(AF_INET, host, &v4) == 1) {
        return (ntohl(v4.s_addr) & 0xFF000000u) == 0x7F000000u;
    }
    return false;
}

static bool resolve_host_to_ip_win(const char *host, char out_ip[MD_MAX_HOST_LEN]) {
    if (!host || !host[0] || !out_ip) return false;
    struct in_addr v4{};
    if (inet_pton(AF_INET, host, &v4) == 1) {
        std::snprintf(out_ip, MD_MAX_HOST_LEN, "%s", host);
        return true;
    }
    struct addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = nullptr;
    if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) return false;
    bool ok = false;
    for (struct addrinfo *it = res; it != nullptr; it = it->ai_next) {
        if (it->ai_family == AF_INET) {
            const struct sockaddr_in *sin = (const struct sockaddr_in *)it->ai_addr;
            if (inet_ntop(AF_INET, &sin->sin_addr, out_ip, MD_MAX_HOST_LEN) != nullptr) {
                ok = true;
                break;
            }
        }
    }
    freeaddrinfo(res);
    return ok;
}

static void append_unique_endpoint_win(MdEndpoint *paths,
                                       size_t *count,
                                       const char *host,
                                       uint16_t port,
                                       MdPathKind kind,
                                       bool allow_loopback) {
    if (!paths || !count || *count >= MD_MAX_PATHS || !host || !host[0] || port == 0u) return;
    char resolved[MD_MAX_HOST_LEN];
    if (!resolve_host_to_ip_win(host, resolved)) return;
    if (!allow_loopback && is_loopback_host_str(resolved)) return;
    for (size_t i = 0u; i < *count; ++i) {
        if (paths[i].port == port && std::strcmp(paths[i].host, resolved) == 0) return;
    }
    std::snprintf(paths[*count].host, sizeof(paths[*count].host), "%s", resolved);
    paths[*count].port = port;
    paths[*count].kind = kind;
    (*count)++;
}

static std::string extract_host_from_url(const std::string &url) {
    std::wstring wurl = utf8_to_wide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hbuf[256]{};
    uc.lpszHostName = hbuf;
    uc.dwHostNameLength = 256u;
    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0u, &uc)) return std::string();
    return wide_to_utf8(hbuf);
}

struct FcWinViewerSession {
    FcWinViewerConfig cfg;
    FcWinViewerCallbacks cbs;
    MdIdentity client_id;
    std::mutex mu;
    MdTransport *transport;
    std::atomic<bool> stopping;
    std::atomic<bool> connected;
    std::atomic<uint64_t> frames_rx;
    std::atomic<uint64_t> fps_window_start_us;
    std::atomic<uint32_t> fps_window_frames;
    std::atomic<uint32_t> client_fps_x10;
    char host_platform[32];
    char host_name[128];
    uint16_t host_max_fps;
    char device_name[MD_MAX_NAME_LEN];
};

static void win_viewer_on_video_frame(void *user_ctx,
                                      const uint8_t *frame_data,
                                      size_t frame_len,
                                      uint32_t frame_id,
                                      uint64_t pts_us,
                                      MdVideoCodec codec,
                                      uint16_t width,
                                      uint16_t height,
                                      uint8_t flags) {
    FcWinViewerSession *s = (FcWinViewerSession *)user_ctx;
    if (!s || s->stopping.load(std::memory_order_acquire)) return;
    s->frames_rx.fetch_add(1u, std::memory_order_relaxed);
    uint64_t now_us = md_now_us();
    uint64_t win_start = s->fps_window_start_us.load(std::memory_order_relaxed);
    if (win_start == 0u) {
        s->fps_window_start_us.store(now_us, std::memory_order_relaxed);
        s->fps_window_frames.store(1u, std::memory_order_relaxed);
    } else {
        uint32_t n = s->fps_window_frames.fetch_add(1u, std::memory_order_relaxed) + 1u;
        uint64_t dt = (now_us > win_start) ? (now_us - win_start) : 0u;
        if (dt >= 500000u) {
            s->client_fps_x10.store((uint32_t)((uint64_t)n * 10000000ULL / dt), std::memory_order_relaxed);
            s->fps_window_start_us.store(now_us, std::memory_order_relaxed);
            s->fps_window_frames.store(0u, std::memory_order_relaxed);
        }
    }
    if (s->cbs.on_frame) {
        s->cbs.on_frame(s->cbs.user_ctx, frame_data, frame_len, frame_id, pts_us, codec, width, height, flags);
    }
}

static void win_viewer_on_ctrl_msg(void *user_ctx,
                                   MdCtrlKind kind,
                                   const uint8_t *payload,
                                   size_t payload_len) {
    FcWinViewerSession *s = (FcWinViewerSession *)user_ctx;
    if (!s || s->stopping.load(std::memory_order_acquire)) return;
    if (kind == MD_CTRL_CLIPBOARD_TEXT && payload && payload_len > 0u && s->cbs.on_clipboard) {
        s->cbs.on_clipboard(s->cbs.user_ctx, (const char *)payload, payload_len);
    } else if (kind == MD_CTRL_CURSOR_SHAPE && payload && payload_len >= 14u && s->cbs.on_cursor_shape) {
        bool visible = (payload[0] != 0u);
        uint8_t fmt = payload[1];
        uint16_t w = (uint16_t)payload[2] | ((uint16_t)payload[3] << 8u);
        uint16_t h = (uint16_t)payload[4] | ((uint16_t)payload[5] << 8u);
        uint16_t hx = (uint16_t)payload[6] | ((uint16_t)payload[7] << 8u);
        uint16_t hy = (uint16_t)payload[8] | ((uint16_t)payload[9] << 8u);
        uint32_t sid = (uint32_t)payload[10] | ((uint32_t)payload[11] << 8u) |
                       ((uint32_t)payload[12] << 16u) | ((uint32_t)payload[13] << 24u);
        const uint8_t *bgra = nullptr;
        size_t bgra_len = 0u;
        if (visible && fmt == 1u && w > 0u && h > 0u && w <= 128u && h <= 128u) {
            size_t expected = (size_t)w * (size_t)h * 4u;
            if (payload_len >= 14u + expected) {
                bgra = payload + 14u;
                bgra_len = expected;
            }
        }
        s->cbs.on_cursor_shape(s->cbs.user_ctx, visible, fmt, w, h, hx, hy, sid, bgra, bgra_len);
    }
}

static void win_viewer_on_audio_frame(void *user_ctx,
                                      const uint8_t *audio_data,
                                      size_t audio_len,
                                      uint32_t seq,
                                      uint64_t pts_us,
                                      uint32_t sample_rate,
                                      uint8_t channels,
                                      uint8_t format,
                                      uint16_t frame_samples) {
    FcWinViewerSession *s = (FcWinViewerSession *)user_ctx;
    if (!s || s->stopping.load(std::memory_order_acquire)) return;
    if (s->cbs.on_audio) {
        s->cbs.on_audio(s->cbs.user_ctx, audio_data, audio_len, seq, pts_us,
                        sample_rate, channels, format, frame_samples);
    }
}

static void win_viewer_on_session_state(void *user_ctx,
                                        MdSessionState state,
                                        const MdTelemetrySnapshot *telemetry) {
    (void)telemetry;
    FcWinViewerSession *s = (FcWinViewerSession *)user_ctx;
    if (!s || s->stopping.load(std::memory_order_acquire)) return;

    const char *phase = "connecting";
    if (state == MD_STATE_CONNECTED) {
        s->connected.store(true, std::memory_order_release);
        phase = "connected";
    } else if (state == MD_STATE_RESUMING) {
        s->connected.store(false, std::memory_order_release);
        phase = "reconnecting";
    } else if (state == MD_STATE_DISCONNECTED || state == MD_STATE_IDLE) {
        s->connected.store(false, std::memory_order_release);
        phase = "disconnected";
    }

    char plat[32];
    char hname[128];
    {
        std::lock_guard<std::mutex> lk(s->mu);
        std::snprintf(plat, sizeof(plat), "%s", s->host_platform);
        std::snprintf(hname, sizeof(hname), "%s", s->host_name);
    }
    if (s->cbs.on_state) {
        s->cbs.on_state(s->cbs.user_ctx, phase, plat, hname, nullptr);
    }
}

static void win_viewer_on_cursor_pos(void *user_ctx,
                                     uint16_t norm_x,
                                     uint16_t norm_y,
                                     uint16_t disp_w,
                                     uint16_t disp_h) {
    FcWinViewerSession *s = (FcWinViewerSession *)user_ctx;
    if (!s || s->stopping.load(std::memory_order_acquire)) return;
    if (s->cbs.on_cursor) {
        s->cbs.on_cursor(s->cbs.user_ctx, norm_x, norm_y, disp_w, disp_h);
    }
}

MdStatus fc_win_viewer_session_create(const FcWinViewerConfig *cfg,
                                      const FcWinViewerCallbacks *cbs,
                                      FcWinViewerSession **out_sess) {
    if (!cfg || !out_sess || !cfg->base_url[0] || !cfg->token[0]) return MD_ERR_INVALID_ARG;
    *out_sess = nullptr;

    FcWinViewerSession *s = new FcWinViewerSession();
    std::memset(&s->cfg, 0, sizeof(s->cfg));
    std::memset(&s->cbs, 0, sizeof(s->cbs));
    std::memset(&s->client_id, 0, sizeof(s->client_id));
    s->cfg = *cfg;
    if (cbs) s->cbs = *cbs;
    if (s->cfg.target_width == 0u || s->cfg.target_height == 0u) {
        s->cfg.target_width = 0u;
        s->cfg.target_height = 0u;
    }
    if (s->cfg.target_fps == 0u) s->cfg.target_fps = 120u;
    if (s->cfg.max_bitrate_kbps == 0u) s->cfg.max_bitrate_kbps = 65000u;
    if (s->cfg.codec != MD_CODEC_H264 && s->cfg.codec != MD_CODEC_HEVC) {
        s->cfg.codec = fc_win_decoder_supports_codec(MD_CODEC_HEVC) ? MD_CODEC_HEVC : MD_CODEC_H264;
    }

    s->transport = nullptr;
    s->stopping.store(false, std::memory_order_relaxed);
    s->connected.store(false, std::memory_order_relaxed);
    s->frames_rx.store(0u, std::memory_order_relaxed);
    s->fps_window_start_us.store(0u, std::memory_order_relaxed);
    s->fps_window_frames.store(0u, std::memory_order_relaxed);
    s->client_fps_x10.store(0u, std::memory_order_relaxed);
    std::snprintf(s->host_platform, sizeof(s->host_platform), "darwin");
    std::snprintf(s->host_name, sizeof(s->host_name), "%s", cfg->host_name[0] ? cfg->host_name : "Computer");
    s->host_max_fps = 120u;

    DWORD cname_len = (DWORD)(sizeof(s->device_name) - 1u);
    if (!GetComputerNameExA(ComputerNameDnsHostname, s->device_name, &cname_len) || !s->device_name[0]) {
        std::snprintf(s->device_name, sizeof(s->device_name), "Windows PC");
    }

    char data_dir[512];
    if (cfg->data_dir[0]) {
        std::snprintf(data_dir, sizeof(data_dir), "%s", cfg->data_dir);
    } else {
        const char *home = std::getenv("USERPROFILE");
        std::snprintf(data_dir, sizeof(data_dir), "%s\\.fastcontrol", (home && home[0]) ? home : ".");
    }
    (void)CreateDirectoryA(data_dir, nullptr);

    char id_path[560];
    std::snprintf(id_path, sizeof(id_path), "%s\\win_client_identity.bin", data_dir);
    MdStatus id_st = md_identity_load_or_create(id_path, &s->client_id);
    if (id_st != MD_OK) {
        delete s;
        return id_st;
    }
    *out_sess = s;
    return MD_OK;
}

MdStatus fc_win_viewer_session_connect(FcWinViewerSession *sess) {
    if (!sess || sess->stopping.load(std::memory_order_acquire)) return MD_ERR_INVALID_ARG;

    char cx_b64[64];
    char ced_b64[64];
    if (md_b64url_encode(sess->client_id.x25519_pk, MD_KEY_LEN, cx_b64, sizeof(cx_b64)) != MD_OK ||
        md_b64url_encode(sess->client_id.ed25519_pk, MD_ED25519_PK_LEN, ced_b64, sizeof(ced_b64)) != MD_OK) {
        return MD_ERR_CRYPTO;
    }

    yyjson_mut_doc *bdoc = yyjson_mut_doc_new(nullptr);
    if (!bdoc) return MD_ERR_NOMEM;
    yyjson_mut_val *broot = yyjson_mut_obj(bdoc);
    yyjson_mut_doc_set_root(bdoc, broot);
    yyjson_mut_obj_add_strcpy(bdoc, broot, "clientX25519Pk", cx_b64);
    yyjson_mut_obj_add_strcpy(bdoc, broot, "clientEd25519Pk", ced_b64);
    yyjson_mut_obj_add_strcpy(bdoc, broot, "deviceName", sess->device_name);
    size_t body_len = 0u;
    char *body_json = yyjson_mut_to_str(bdoc, &body_len);
    yyjson_mut_doc_free(bdoc);
    if (!body_json) return MD_ERR_NOMEM;

    std::string base_clean(sess->cfg.base_url);
    while (!base_clean.empty() && base_clean.back() == '/') base_clean.pop_back();
    std::string boot_url = base_clean + "/api/screen/bootstrap";

    std::vector<std::pair<std::string, std::string>> hdrs = {
        {"Authorization", std::string("Bearer ") + sess->cfg.token},
        {"Content-Type", "application/json"}
    };
    int http_status = 0;
    std::string resp_body;
    std::string http_err;
    bool ok = fc_win_http_request_sync(boot_url, "POST", hdrs,
                                       (const uint8_t *)body_json, body_len,
                                       sess->cfg.tls_pin, false, 8000u,
                                       &http_status, nullptr, &resp_body, nullptr, &http_err);
    std::free(body_json);

    if (!ok || http_status != 200 || resp_body.empty()) {
        std::string msg = !http_err.empty() ? http_err :
                          (http_status == 401 ? "Pairing Token Rejected" :
                           http_status == 503 ? "Screen Streaming Unavailable On This Host" :
                           "Could Not Bootstrap Live Screen");
        if (sess->cbs.on_state) {
            sess->cbs.on_state(sess->cbs.user_ctx, "failed", sess->host_platform, sess->host_name, msg.c_str());
        }
        return (http_status == 401) ? MD_ERR_AUTH : MD_ERR_IO;
    }

    yyjson_doc *rdoc = yyjson_read(resp_body.data(), resp_body.size(), 0);
    if (!rdoc) return MD_ERR_PROTOCOL;
    yyjson_val *rroot = yyjson_doc_get_root(rdoc);
    if (!rroot || !yyjson_is_obj(rroot)) {
        yyjson_doc_free(rdoc);
        return MD_ERR_PROTOCOL;
    }

    yyjson_val *v_avail = yyjson_obj_get(rroot, "available");
    if (!v_avail || !yyjson_get_bool(v_avail)) {
        yyjson_val *v_err = yyjson_obj_get(rroot, "error");
        const char *emsg = (v_err && yyjson_is_str(v_err)) ? yyjson_get_str(v_err) : "Live Screen Unavailable";
        if (sess->cbs.on_state) {
            sess->cbs.on_state(sess->cbs.user_ctx, "failed", sess->host_platform, sess->host_name, emsg);
        }
        yyjson_doc_free(rdoc);
        return MD_ERR_UNSUPPORTED;
    }

    yyjson_val *v_port = yyjson_obj_get(rroot, "udpPort");
    yyjson_val *v_hx = yyjson_obj_get(rroot, "hostX25519Pk");
    yyjson_val *v_plat = yyjson_obj_get(rroot, "platform");
    yyjson_val *v_hname = yyjson_obj_get(rroot, "hostName");
    yyjson_val *v_seq = yyjson_obj_get(rroot, "handshakeSeqFloor");
    yyjson_val *v_mfps = yyjson_obj_get(rroot, "maxFps");
    yyjson_val *v_eps = yyjson_obj_get(rroot, "endpoints");

    uint16_t udp_port = (v_port && yyjson_is_uint(v_port)) ? (uint16_t)yyjson_get_uint(v_port) : MD_DEFAULT_PORT;
    uint8_t host_x25519_pk[MD_KEY_LEN];
    size_t hx_len = 0u;
    if (!v_hx || !yyjson_is_str(v_hx) ||
        md_b64url_decode(yyjson_get_str(v_hx), host_x25519_pk, sizeof(host_x25519_pk), &hx_len) != MD_OK ||
        hx_len != MD_KEY_LEN) {
        yyjson_doc_free(rdoc);
        return MD_ERR_PROTOCOL;
    }

    uint64_t seq_floor = (v_seq && yyjson_is_uint(v_seq)) ? yyjson_get_uint(v_seq) : 0u;
    uint16_t max_fps = (v_mfps && yyjson_is_uint(v_mfps)) ? (uint16_t)yyjson_get_uint(v_mfps) : 120u;
    if (max_fps < 30u || max_fps > 240u) max_fps = 120u;

    {
        std::lock_guard<std::mutex> lk(sess->mu);
        if (v_plat && yyjson_is_str(v_plat) && yyjson_get_str(v_plat)[0]) {
            std::snprintf(sess->host_platform, sizeof(sess->host_platform), "%s", yyjson_get_str(v_plat));
        }
        if (v_hname && yyjson_is_str(v_hname) && yyjson_get_str(v_hname)[0]) {
            std::snprintf(sess->host_name, sizeof(sess->host_name), "%s", yyjson_get_str(v_hname));
        }
        sess->host_max_fps = max_fps;
    }

    MdEndpoint paths[MD_MAX_PATHS];
    size_t path_count = 0u;
    std::string bhost = extract_host_from_url(base_clean);
    bool base_is_loopback = is_loopback_host_str(bhost.c_str());
    if (!bhost.empty()) {
        MdPathKind bk = is_tailscale_ip_str(bhost.c_str()) ? MD_PATH_TAILSCALE : MD_PATH_LAN;
        append_unique_endpoint_win(paths, &path_count, bhost.c_str(), udp_port, bk, base_is_loopback);
    }

    if (v_eps && yyjson_is_arr(v_eps)) {
        size_t idx = 0u, max_i = 0u;
        yyjson_val *item = nullptr;
        yyjson_arr_foreach(v_eps, idx, max_i, item) {
            if (!yyjson_is_obj(item)) continue;
            yyjson_val *vh = yyjson_obj_get(item, "host");
            yyjson_val *vp = yyjson_obj_get(item, "port");
            yyjson_val *vk = yyjson_obj_get(item, "kind");
            if (!vh || !yyjson_is_str(vh)) continue;
            uint16_t ep_port = (vp && yyjson_is_uint(vp)) ? (uint16_t)yyjson_get_uint(vp) : udp_port;
            const char *kstr = (vk && yyjson_is_str(vk)) ? yyjson_get_str(vk) : "lan";
            if (std::strcmp(kstr, "tailscale") != 0 && !is_tailscale_ip_str(yyjson_get_str(vh))) {
                append_unique_endpoint_win(paths, &path_count, yyjson_get_str(vh), ep_port, MD_PATH_LAN, base_is_loopback);
            }
        }
        yyjson_arr_foreach(v_eps, idx, max_i, item) {
            if (!yyjson_is_obj(item)) continue;
            yyjson_val *vh = yyjson_obj_get(item, "host");
            yyjson_val *vp = yyjson_obj_get(item, "port");
            yyjson_val *vk = yyjson_obj_get(item, "kind");
            if (!vh || !yyjson_is_str(vh)) continue;
            uint16_t ep_port = (vp && yyjson_is_uint(vp)) ? (uint16_t)yyjson_get_uint(vp) : udp_port;
            const char *kstr = (vk && yyjson_is_str(vk)) ? yyjson_get_str(vk) : "lan";
            if (std::strcmp(kstr, "tailscale") == 0 || is_tailscale_ip_str(yyjson_get_str(vh))) {
                append_unique_endpoint_win(paths, &path_count, yyjson_get_str(vh), ep_port, MD_PATH_TAILSCALE, base_is_loopback);
            }
        }
    }
    yyjson_doc_free(rdoc);

    if (path_count == 0u) return MD_ERR_SOCKET;
    if (sess->stopping.load(std::memory_order_acquire)) return MD_ERR_INVALID_ARG;

    MdClientTransportConfig tcfg{};
    tcfg.client_identity = &sess->client_id;
    std::memcpy(tcfg.host_x25519_pk, host_x25519_pk, MD_KEY_LEN);
    std::snprintf(tcfg.device_name, sizeof(tcfg.device_name), "%s", sess->device_name);
    tcfg.path_count = path_count;
    for (size_t i = 0u; i < path_count; ++i) tcfg.paths[i] = paths[i];
    tcfg.initial_stream.target_width = sess->cfg.target_width;
    tcfg.initial_stream.target_height = sess->cfg.target_height;
    tcfg.initial_stream.target_fps = std::min(sess->cfg.target_fps, max_fps);
    tcfg.initial_stream.max_bitrate_kbps = sess->cfg.max_bitrate_kbps;
    tcfg.initial_stream.codec = sess->cfg.codec;
    tcfg.initial_stream.preset = sess->cfg.preset;
    tcfg.initial_stream.hi_dpi = MD_STREAM_FLAG_HIDPI | MD_STREAM_FLAG_CLIENT_CURSOR |
                                 (sess->cfg.stream_audio ? MD_STREAM_FLAG_AUDIO : 0u);
    tcfg.initial_handshake_seq = seq_floor + 1u;
    tcfg.callbacks.user_ctx = sess;
    tcfg.callbacks.on_video_frame = win_viewer_on_video_frame;
    tcfg.callbacks.on_ctrl_msg = win_viewer_on_ctrl_msg;
    tcfg.callbacks.on_session_state = win_viewer_on_session_state;
    tcfg.callbacks.on_cursor_pos = win_viewer_on_cursor_pos;
    tcfg.callbacks.on_audio_frame = win_viewer_on_audio_frame;

    MdTransport *tr = nullptr;
    MdStatus tst = md_transport_client_create(&tcfg, &tr);
    if (tst != MD_OK || !tr) return tst != MD_OK ? tst : MD_ERR_NOMEM;

    {
        std::lock_guard<std::mutex> lk(sess->mu);
        if (sess->stopping.load(std::memory_order_acquire)) {
            md_transport_destroy(tr);
            return MD_ERR_INVALID_ARG;
        }
        sess->transport = tr;
    }

    tst = md_transport_client_connect(tr);
    if (tst != MD_OK) {
        if (sess->cbs.on_state) {
            sess->cbs.on_state(sess->cbs.user_ctx, "failed", sess->host_platform, sess->host_name, "UDP Handshake Failed");
        }
        return tst;
    }
    (void)md_transport_client_send_ctrl(tr, MD_CTRL_WAKE_DISPLAY, nullptr, 0u);
    return MD_OK;
}

MdStatus fc_win_viewer_session_send_mouse(FcWinViewerSession *sess, const MdMouseEvent *ev, bool fast_path) {
    if (!sess || !ev) return MD_ERR_INVALID_ARG;
    uint8_t wire[32];
    size_t wlen = 0u;
    MdStatus st = md_input_encode_mouse(ev, wire, sizeof(wire), &wlen);
    if (st != MD_OK) return st;
    MdTransport *tr = nullptr;
    {
        std::lock_guard<std::mutex> lk(sess->mu);
        tr = sess->transport;
    }
    if (!tr) return MD_ERR_INVALID_ARG;
    return fast_path ? md_transport_client_send_mouse_fast(tr, wire, wlen)
                     : md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_MOUSE, wire, wlen);
}

MdStatus fc_win_viewer_session_send_scroll(FcWinViewerSession *sess, const MdScrollEvent *ev) {
    if (!sess || !ev) return MD_ERR_INVALID_ARG;
    uint8_t wire[32];
    size_t wlen = 0u;
    MdStatus st = md_input_encode_scroll(ev, wire, sizeof(wire), &wlen);
    if (st != MD_OK) return st;
    MdTransport *tr = nullptr;
    {
        std::lock_guard<std::mutex> lk(sess->mu);
        tr = sess->transport;
    }
    if (!tr) return MD_ERR_INVALID_ARG;
    return md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_SCROLL, wire, wlen);
}

MdStatus fc_win_viewer_session_send_key(FcWinViewerSession *sess, const MdKeyEvent *ev) {
    if (!sess || !ev) return MD_ERR_INVALID_ARG;
    uint8_t wire[16];
    size_t wlen = 0u;
    MdStatus st = md_input_encode_key(ev, wire, sizeof(wire), &wlen);
    if (st != MD_OK) return st;
    MdTransport *tr = nullptr;
    {
        std::lock_guard<std::mutex> lk(sess->mu);
        tr = sess->transport;
    }
    if (!tr) return MD_ERR_INVALID_ARG;
    return md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_KEY, wire, wlen);
}

MdStatus fc_win_viewer_session_send_clipboard(FcWinViewerSession *sess, const char *utf8, size_t len) {
    if (!sess || !utf8 || len == 0u || len > 262144u) return MD_ERR_INVALID_ARG;
    MdTransport *tr = nullptr;
    {
        std::lock_guard<std::mutex> lk(sess->mu);
        tr = sess->transport;
    }
    if (!tr) return MD_ERR_INVALID_ARG;
    return md_transport_client_send_ctrl(tr, MD_CTRL_CLIPBOARD_TEXT, (const uint8_t *)utf8, len);
}

MdStatus fc_win_viewer_session_set_stream_config(FcWinViewerSession *sess, const MdStreamConfig *cfg) {
    if (!sess || !cfg) return MD_ERR_INVALID_ARG;
    MdTransport *tr = nullptr;
    {
        std::lock_guard<std::mutex> lk(sess->mu);
        tr = sess->transport;
    }
    if (!tr) return MD_ERR_INVALID_ARG;
    return md_transport_client_set_stream_config(tr, cfg);
}

MdStatus fc_win_viewer_session_request_idr(FcWinViewerSession *sess) {
    if (!sess) return MD_ERR_INVALID_ARG;
    MdTransport *tr = nullptr;
    {
        std::lock_guard<std::mutex> lk(sess->mu);
        tr = sess->transport;
    }
    if (!tr) return MD_ERR_INVALID_ARG;
    return md_transport_client_request_idr(tr);
}

void fc_win_viewer_session_get_telemetry(const FcWinViewerSession *sess, MdTelemetrySnapshot *out_snap) {
    if (!out_snap) return;
    std::memset(out_snap, 0, sizeof(*out_snap));
    if (!sess) return;
    FcWinViewerSession *ms = const_cast<FcWinViewerSession *>(sess);
    MdTransport *tr = nullptr;
    {
        std::lock_guard<std::mutex> lk(ms->mu);
        tr = ms->transport;
    }
    if (tr) md_transport_get_telemetry(tr, out_snap);
    uint32_t cfps = sess->client_fps_x10.load(std::memory_order_relaxed);
    if (cfps > 0u) out_snap->fps_x10 = cfps;
}

void fc_win_viewer_session_disconnect(FcWinViewerSession *sess) {
    if (!sess) return;
    sess->stopping.store(true, std::memory_order_release);
    sess->connected.store(false, std::memory_order_release);
    MdTransport *tr = nullptr;
    {
        std::lock_guard<std::mutex> lk(sess->mu);
        tr = sess->transport;
        sess->transport = nullptr;
    }
    if (tr) {
        (void)md_transport_client_disconnect(tr);
        md_transport_stop(tr);
        md_transport_destroy(tr);
    }
}

void fc_win_viewer_session_destroy(FcWinViewerSession *sess) {
    if (!sess) return;
    fc_win_viewer_session_disconnect(sess);
    md_identity_wipe(&sess->client_id);
    delete sess;
}

/* =========================================================================
 * Native Win32 Full-Screen D3D11 + DXGI Flip-Model Remote Desktop Window
 * ========================================================================= */

namespace {

static const UINT kWmViewerState = WM_APP + 201;
static const UINT kWmViewerClipboard = WM_APP + 202;
static const UINT kWmViewerCursorShape = WM_APP + 203;
static const UINT kTimerStats = 1;
static const UINT kTimerHideBar = 2;

struct WinCursorShapePayload {
    bool visible;
    uint8_t fmt;
    uint16_t width;
    uint16_t height;
    uint16_t hot_x;
    uint16_t hot_y;
    uint32_t shape_id;
    std::vector<uint8_t> bgra;
};

static const int kCmdToggleSwap = 1001;
static const int kCmdToggleFullScreen = 1002;
static const int kCmdDisconnect = 1003;
static const int kCmdToggleAudio = 1004;
static const int kCmdStreamMenu = 1005;
static const int kCmdResNative = 1101;
static const int kCmdRes2560 = 1102;
static const int kCmdRes1920 = 1103;
static const int kCmdFps60 = 1111;
static const int kCmdFps120 = 1112;
static const int kCmdCodecHevc = 1121;
static const int kCmdCodecH264 = 1122;

class FcWinAudioPlayer {
public:
    FcWinAudioPlayer() = default;
    ~FcWinAudioPlayer() { stop(); }

    void start(uint32_t sample_rate = 48000u) {
        if (sample_rate < 8000u || sample_rate > 96000u) sample_rate = 48000u;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (running_ && sample_rate_ == sample_rate) return;
        }
        stop();
        {
            std::lock_guard<std::mutex> lk(mu_);
            sample_rate_ = sample_rate;
            ring_.assign((size_t)sample_rate * 4u / 4u, 0u);
            rd_ = wr_ = used_ = 0u;
            running_ = true;
        }
        stop_flag_.store(false, std::memory_order_release);
        worker_ = std::thread([this]() { runLoop(); });
    }

    void stop() {
        stop_flag_.store(true, std::memory_order_release);
        if (worker_.joinable()) {
            worker_.join();
        }
        std::lock_guard<std::mutex> lk(mu_);
        running_ = false;
        ring_.clear();
        rd_ = wr_ = used_ = 0u;
    }

    void enqueue(const uint8_t *pcm, size_t len, uint32_t sample_rate) {
        if (!pcm || len == 0u) return;
        bool need_restart = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!running_) return;
            if (sample_rate >= 8000u && sample_rate <= 96000u && sample_rate != sample_rate_) {
                need_restart = true;
            }
        }
        if (need_restart) {
            start(sample_rate);
        }
        std::lock_guard<std::mutex> lk(mu_);
        if (!running_ || ring_.empty()) return;
        size_t cap = ring_.size();
        size_t max_backlog = ((size_t)sample_rate_ * 4u * 75u) / 1000u;
        size_t target_backlog = ((size_t)sample_rate_ * 4u * 20u) / 1000u;
        if (max_backlog > cap) max_backlog = cap;
        if (used_ + len > max_backlog) {
            size_t drop = (used_ + len > target_backlog) ? (used_ + len - target_backlog) : 0u;
            if (drop > used_) drop = used_;
            drop &= ~3u;
            rd_ = (rd_ + drop) % cap;
            used_ -= drop;
        }
        if (len > cap - used_) {
            size_t drop = (len - (cap - used_) + 3u) & ~3u;
            if (drop > used_) drop = used_;
            rd_ = (rd_ + drop) % cap;
            used_ -= drop;
        }
        size_t to_write = std::min(len, cap - used_);
        size_t first = std::min(to_write, cap - wr_);
        std::memcpy(ring_.data() + wr_, pcm, first);
        if (to_write > first) {
            std::memcpy(ring_.data(), pcm + first, to_write - first);
        }
        wr_ = (wr_ + to_write) % cap;
        used_ += to_write;
    }

private:
    void runLoop() {
        HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool co_init = SUCCEEDED(co_hr);
        DWORD tidx = 0u;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &tidx);

        while (!stop_flag_.load(std::memory_order_acquire)) {
            uint32_t sr = 48000u;
            {
                std::lock_guard<std::mutex> lk(mu_);
                sr = sample_rate_;
            }
            IMMDeviceEnumerator *enumerator = nullptr;
            IMMDevice *device = nullptr;
            IAudioClient *client = nullptr;
            IAudioRenderClient *render = nullptr;
            UINT32 buf_frames = 0u;

            HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                          __uuidof(IMMDeviceEnumerator),
                                          reinterpret_cast<void **>(&enumerator));
            if (SUCCEEDED(hr) && enumerator) {
                hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
            }
            if (SUCCEEDED(hr) && device) {
                hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                      reinterpret_cast<void **>(&client));
            }
            if (SUCCEEDED(hr) && client) {
                WAVEFORMATEX wfx{};
                wfx.wFormatTag = WAVE_FORMAT_PCM;
                wfx.nChannels = 2u;
                wfx.nSamplesPerSec = sr;
                wfx.wBitsPerSample = 16u;
                wfx.nBlockAlign = 4u;
                wfx.nAvgBytesPerSec = sr * 4u;
                DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                              AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 400000, 0, &wfx, nullptr);
            }
            if (SUCCEEDED(hr) && client) {
                hr = client->GetBufferSize(&buf_frames);
            }
            if (SUCCEEDED(hr) && client) {
                hr = client->GetService(__uuidof(IAudioRenderClient),
                                        reinterpret_cast<void **>(&render));
            }
            if (SUCCEEDED(hr) && client && render && buf_frames > 0u) {
                BYTE *init_dst = nullptr;
                if (SUCCEEDED(render->GetBuffer(buf_frames, &init_dst)) && init_dst) {
                    (void)render->ReleaseBuffer(buf_frames, AUDCLNT_BUFFERFLAGS_SILENT);
                }
                hr = client->Start();
            }
            if (FAILED(hr) || !client || !render || buf_frames == 0u) {
                if (render) render->Release();
                if (client) client->Release();
                if (device) device->Release();
                if (enumerator) enumerator->Release();
                Sleep(200);
                continue;
            }

            while (!stop_flag_.load(std::memory_order_acquire)) {
                UINT32 padding = 0u;
                HRESULT phr = client->GetCurrentPadding(&padding);
                if (FAILED(phr)) break;
                UINT32 avail = (buf_frames > padding) ? (buf_frames - padding) : 0u;
                if (avail >= 240u) {
                    UINT32 want_frames = std::min<UINT32>(avail, 480u);
                    BYTE *dst = nullptr;
                    if (SUCCEEDED(render->GetBuffer(want_frames, &dst)) && dst) {
                        size_t need_bytes = (size_t)want_frames * 4u;
                        size_t copied = 0u;
                        {
                            std::lock_guard<std::mutex> lk(mu_);
                            if (used_ > 0u && !ring_.empty()) {
                                size_t cap = ring_.size();
                                copied = std::min(need_bytes, used_) & ~3u;
                                size_t first = std::min(copied, cap - rd_);
                                std::memcpy(dst, ring_.data() + rd_, first);
                                if (copied > first) {
                                    std::memcpy(dst + first, ring_.data(), copied - first);
                                }
                                rd_ = (rd_ + copied) % cap;
                                used_ -= copied;
                            }
                        }
                        if (copied == 0u) {
                            (void)render->ReleaseBuffer(want_frames, AUDCLNT_BUFFERFLAGS_SILENT);
                        } else {
                            if (copied < need_bytes) {
                                std::memset(dst + copied, 0, need_bytes - copied);
                            }
                            (void)render->ReleaseBuffer(want_frames, 0u);
                        }
                    }
                }
                Sleep(4);
            }

            (void)client->Stop();
            render->Release();
            client->Release();
            device->Release();
            enumerator->Release();
        }

        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (co_init) CoUninitialize();
    }

    std::mutex mu_;
    std::vector<uint8_t> ring_;
    size_t rd_ = 0u, wr_ = 0u, used_ = 0u;
    uint32_t sample_rate_ = 48000u;
    bool running_ = false;
    std::atomic<bool> stop_flag_{true};
    std::thread worker_;
};

struct FcWinViewerWindow {
    FcWinViewerConfig cfg{};
    FcWinViewerUiEventFn ui_cb = nullptr;
    void *ui_ctx = nullptr;
    std::string server_key;

    HWND hwnd = nullptr;
    HWND toolbar_hwnd = nullptr;
    HWND label_hwnd = nullptr;
    HWND btn_stream = nullptr;
    HWND btn_audio = nullptr;
    HWND btn_swap = nullptr;
    HWND btn_fs = nullptr;
    HWND btn_disc = nullptr;
    HFONT ui_font = nullptr;
    HFONT mono_font = nullptr;
    HBRUSH pill_brush = nullptr;

    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    IDXGISwapChain1 *swapchain = nullptr;
    ID3D11VideoDevice *video_dev = nullptr;
    ID3D11VideoContext *video_ctx = nullptr;
    ID3D11VideoProcessorEnumerator *vp_enum = nullptr;
    ID3D11VideoProcessor *vp = nullptr;
    ID3D11Texture2D *cpu_nv12 = nullptr;
    UINT cpu_nv12_w = 0u, cpu_nv12_h = 0u;
    UINT vp_in_w = 0u, vp_in_h = 0u, vp_out_w = 0u, vp_out_h = 0u;
    bool allow_tearing = false;

    std::mutex render_mu;
    FcWinMftDecoder decoder;
    FcWinViewerSession *session = nullptr;
    std::thread connect_thread;

    std::atomic<bool> closing{false};
    std::atomic<bool> first_frame{false};
    std::atomic<bool> awaiting_keyframe{true};
    std::atomic<uint64_t> last_idr_req_us{0};
    std::atomic<uint16_t> video_w{1920u};
    std::atomic<uint16_t> video_h{1080u};
    std::atomic<bool> swap_ctrl_cmd{true};
    std::atomic<bool> cursor_highlight{false};
    std::atomic<bool> sync_clipboard{true};
    std::atomic<bool> stream_audio{false};
    std::atomic<DWORD> last_clip_seq{0u};
    FcWinAudioPlayer audio_player;

    bool fullscreen = false;
    RECT saved_rect{};
    DWORD saved_style = 0u;
    bool toolbar_visible = true;
    bool cursor_hidden = false;
    bool has_client_cursor = false;
    bool remote_cursor_visible = true;
    bool pointer_in_video = false;
    uint32_t remote_cursor_shape_id = 0u;
    HCURSOR remote_cursor = nullptr;
    bool tracking_mouse = false;
    std::set<uint16_t> held_keys;
    std::string host_display_name;
    std::string host_platform = "darwin";
    std::string status_text = "Connecting";
    DWORD mmcss_idx = 0u;
    HANDLE mmcss_handle = nullptr;

    void setCursorHidden(bool hide) {
        if (hide && !cursor_hidden) {
            ShowCursor(FALSE);
            cursor_hidden = true;
        } else if (!hide && cursor_hidden) {
            ShowCursor(TRUE);
            cursor_hidden = false;
        }
    }

    void updateRemoteCursor(const WinCursorShapePayload &p) {
        if (!p.visible) {
            has_client_cursor = true;
            remote_cursor_visible = false;
            setCursorHidden(false);
            if (pointer_in_video && !toolbar_visible) SetCursor(nullptr);
            return;
        }
        if (p.fmt == 0u) {
            if (remote_cursor) {
                DestroyIcon((HICON)remote_cursor);
                remote_cursor = nullptr;
            }
            remote_cursor_shape_id = 0u;
            has_client_cursor = true;
            remote_cursor_visible = true;
            setCursorHidden(false);
            if (pointer_in_video && !toolbar_visible) {
                SetCursor(LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW)));
            }
            return;
        }
        if (p.fmt != 1u || p.width == 0u || p.height == 0u || p.width > 128u || p.height > 128u ||
            p.bgra.size() < (size_t)p.width * (size_t)p.height * 4u) {
            return;
        }
        if (p.shape_id != 0u && p.shape_id == remote_cursor_shape_id && remote_cursor != nullptr) {
            has_client_cursor = true;
            remote_cursor_visible = true;
            setCursorHidden(false);
            if (pointer_in_video && !toolbar_visible) SetCursor(remote_cursor);
            return;
        }
        BITMAPV5HEADER bi{};
        bi.bV5Size = sizeof(bi);
        bi.bV5Width = (LONG)p.width;
        bi.bV5Height = -(LONG)p.height; /* top-down DIB */
        bi.bV5Planes = 1u;
        bi.bV5BitCount = 32u;
        bi.bV5Compression = BI_BITFIELDS;
        bi.bV5RedMask = 0x00FF0000u;
        bi.bV5GreenMask = 0x0000FF00u;
        bi.bV5BlueMask = 0x000000FFu;
        bi.bV5AlphaMask = 0xFF000000u;

        void *bits = nullptr;
        HDC hdc = GetDC(nullptr);
        HBITMAP hbm_color = CreateDIBSection(hdc, reinterpret_cast<const BITMAPINFO *>(&bi),
                                             DIB_RGB_COLORS, &bits, nullptr, 0u);
        if (hdc) ReleaseDC(nullptr, hdc);
        if (!hbm_color || !bits) {
            if (hbm_color) DeleteObject(hbm_color);
            return;
        }
        std::memcpy(bits, p.bgra.data(), (size_t)p.width * (size_t)p.height * 4u);

        HBITMAP hbm_mask = CreateBitmap((int)p.width, (int)p.height, 1u, 1u, nullptr);
        if (!hbm_mask) {
            DeleteObject(hbm_color);
            return;
        }
        ICONINFO ii{};
        ii.fIcon = FALSE;
        ii.xHotspot = p.hot_x;
        ii.yHotspot = p.hot_y;
        ii.hbmMask = hbm_mask;
        ii.hbmColor = hbm_color;
        HCURSOR cur = (HCURSOR)CreateIconIndirect(&ii);
        DeleteObject(hbm_mask);
        DeleteObject(hbm_color);
        if (!cur) return;

        if (remote_cursor) DestroyIcon((HICON)remote_cursor);
        remote_cursor = cur;
        remote_cursor_shape_id = p.shape_id;
        has_client_cursor = true;
        remote_cursor_visible = true;
        setCursorHidden(false);
        if (pointer_in_video && !toolbar_visible) SetCursor(remote_cursor);
    }

    void releaseHeldKeys() {
        if (!session || held_keys.empty()) {
            held_keys.clear();
            return;
        }
        for (uint16_t kc : held_keys) {
            MdKeyEvent ev{};
            ev.mac_keycode = kc;
            ev.is_down = 0u;
            ev.modifiers = 0u;
            (void)fc_win_viewer_session_send_key(session, &ev);
        }
        held_keys.clear();
    }

    bool initD3D11(HWND target) {
        UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                       &fl, 1u, D3D11_SDK_VERSION, &device, nullptr, &ctx);
        if (FAILED(hr) || !device || !ctx) return false;

        ID3D10Multithread *mt = nullptr;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
        }
        (void)device->QueryInterface(IID_PPV_ARGS(&video_dev));
        (void)ctx->QueryInterface(IID_PPV_ARGS(&video_ctx));

        IDXGIDevice *dxgi_dev = nullptr;
        IDXGIAdapter *adapter = nullptr;
        IDXGIFactory2 *factory2 = nullptr;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) || !dxgi_dev) return false;
        if (FAILED(dxgi_dev->GetAdapter(&adapter)) || !adapter) { dxgi_dev->Release(); return false; }
        hr = adapter->GetParent(IID_PPV_ARGS(&factory2));
        adapter->Release();
        dxgi_dev->Release();
        if (FAILED(hr) || !factory2) return false;

        IDXGIFactory5 *factory5 = nullptr;
        if (SUCCEEDED(factory2->QueryInterface(IID_PPV_ARGS(&factory5))) && factory5) {
            BOOL tearing = FALSE;
            if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) {
                allow_tearing = (tearing != FALSE);
            }
            factory5->Release();
        }

        RECT rc{};
        GetClientRect(target, &rc);
        UINT w = (UINT)std::max<LONG>(64, rc.right - rc.left);
        UINT h = (UINT)std::max<LONG>(64, rc.bottom - rc.top);

        DXGI_SWAP_CHAIN_DESC1 scd{};
        scd.Width = w;
        scd.Height = h;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1u;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2u;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.Flags = allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;

        hr = factory2->CreateSwapChainForHwnd(device, target, &scd, nullptr, nullptr, &swapchain);
        factory2->Release();
        return SUCCEEDED(hr) && swapchain != nullptr;
    }

    void resizeSwapChain(UINT w, UINT h) {
        std::lock_guard<std::mutex> lk(render_mu);
        if (!swapchain || w < 16u || h < 16u) return;
        if (vp) { vp->Release(); vp = nullptr; }
        if (vp_enum) { vp_enum->Release(); vp_enum = nullptr; }
        vp_in_w = vp_in_h = vp_out_w = vp_out_h = 0u;
        (void)swapchain->ResizeBuffers(2u, w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                                       allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);
    }

    bool ensureVideoProcessor(UINT in_w, UINT in_h, UINT out_w, UINT out_h) {
        if (!video_dev || !video_ctx) return false;
        if (vp && vp_enum && vp_in_w == in_w && vp_in_h == in_h && vp_out_w == out_w && vp_out_h == out_h) {
            return true;
        }
        if (vp) { vp->Release(); vp = nullptr; }
        if (vp_enum) { vp_enum->Release(); vp_enum = nullptr; }
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputWidth = in_w;
        desc.InputHeight = in_h;
        desc.OutputWidth = out_w;
        desc.OutputHeight = out_h;
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(video_dev->CreateVideoProcessorEnumerator(&desc, &vp_enum)) || !vp_enum) return false;
        if (FAILED(video_dev->CreateVideoProcessor(vp_enum, 0u, &vp)) || !vp) {
            vp_enum->Release();
            vp_enum = nullptr;
            return false;
        }
        vp_in_w = in_w;
        vp_in_h = in_h;
        vp_out_w = out_w;
        vp_out_h = out_h;
        return true;
    }

    void presentSample(IMFSample *sample) {
        if (!sample || !swapchain || !device || !ctx || !video_dev || !video_ctx) return;
        IMFMediaBuffer *buf = nullptr;
        if (FAILED(sample->GetBufferByIndex(0u, &buf)) || !buf) return;

        ID3D11Texture2D *in_tex = nullptr;
        UINT subres = 0u;
        bool release_tex = false;

        IMFDXGIBuffer *dxgi_buf = nullptr;
        if (SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(&dxgi_buf))) && dxgi_buf) {
            if (SUCCEEDED(dxgi_buf->GetResource(IID_PPV_ARGS(&in_tex))) && in_tex) {
                (void)dxgi_buf->GetSubresourceIndex(&subres);
                release_tex = true;
            }
            dxgi_buf->Release();
        } else {
            UINT w = decoder.width();
            UINT h = decoder.height();
            if (w > 0u && h > 0u) {
                if (!cpu_nv12 || cpu_nv12_w != w || cpu_nv12_h != h) {
                    if (cpu_nv12) { cpu_nv12->Release(); cpu_nv12 = nullptr; }
                    D3D11_TEXTURE2D_DESC td{};
                    td.Width = w;
                    td.Height = h;
                    td.MipLevels = 1u;
                    td.ArraySize = 1u;
                    td.Format = DXGI_FORMAT_NV12;
                    td.SampleDesc.Count = 1u;
                    td.Usage = D3D11_USAGE_DYNAMIC;
                    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                    if (SUCCEEDED(device->CreateTexture2D(&td, nullptr, &cpu_nv12))) {
                        cpu_nv12_w = w;
                        cpu_nv12_h = h;
                    }
                }
                if (cpu_nv12) {
                    BYTE *src = nullptr;
                    DWORD cur = 0u;
                    if (SUCCEEDED(buf->Lock(&src, nullptr, &cur)) && src) {
                        D3D11_MAPPED_SUBRESOURCE mapped{};
                        if (SUCCEEDED(ctx->Map(cpu_nv12, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
                            UINT rows = h + h / 2u;
                            for (UINT r = 0u; r < rows; ++r) {
                                size_t off = (size_t)r * w;
                                if (off + w <= cur) {
                                    std::memcpy((uint8_t *)mapped.pData + (size_t)r * mapped.RowPitch, src + off, w);
                                }
                            }
                            ctx->Unmap(cpu_nv12, 0u);
                            in_tex = cpu_nv12;
                            subres = 0u;
                        }
                        (void)buf->Unlock();
                    }
                }
            }
        }
        buf->Release();
        if (!in_tex) return;

        ID3D11Texture2D *back = nullptr;
        if (SUCCEEDED(swapchain->GetBuffer(0u, IID_PPV_ARGS(&back))) && back) {
            D3D11_TEXTURE2D_DESC bdesc{};
            back->GetDesc(&bdesc);
            UINT vw = decoder.width() ? decoder.width() : bdesc.Width;
            UINT vh = decoder.height() ? decoder.height() : bdesc.Height;
            video_w.store((uint16_t)vw, std::memory_order_relaxed);
            video_h.store((uint16_t)vh, std::memory_order_relaxed);

            if (ensureVideoProcessor(vw, vh, bdesc.Width, bdesc.Height)) {
                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
                ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                ivd.Texture2D.ArraySlice = subres;
                ID3D11VideoProcessorInputView *iv = nullptr;

                D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
                ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                ID3D11VideoProcessorOutputView *ov = nullptr;

                if (SUCCEEDED(video_dev->CreateVideoProcessorInputView(in_tex, vp_enum, &ivd, &iv)) &&
                    SUCCEEDED(video_dev->CreateVideoProcessorOutputView(back, vp_enum, &ovd, &ov))) {
                    double rx = 0, ry = 0, rw = 0, rh = 0;
                    fc_win_viewer_compute_video_rect((double)bdesc.Width, (double)bdesc.Height,
                                                     (uint16_t)vw, (uint16_t)vh, &rx, &ry, &rw, &rh);
                    RECT src_r{0, 0, (LONG)vw, (LONG)vh};
                    RECT dst_r{(LONG)std::llround(rx), (LONG)std::llround(ry),
                               (LONG)std::llround(rx + rw), (LONG)std::llround(ry + rh)};
                    D3D11_VIDEO_COLOR bg{};
                    bg.RGBA = {0.0f, 0.0f, 0.0f, 1.0f};
                    video_ctx->VideoProcessorSetOutputBackgroundColor(vp, FALSE, &bg);
                    video_ctx->VideoProcessorSetStreamSourceRect(vp, 0u, TRUE, &src_r);
                    video_ctx->VideoProcessorSetStreamDestRect(vp, 0u, TRUE, &dst_r);

                    D3D11_VIDEO_PROCESSOR_STREAM st{};
                    st.Enable = TRUE;
                    st.pInputSurface = iv;
                    if (SUCCEEDED(video_ctx->VideoProcessorBlt(vp, ov, 0u, 1u, &st))) {
                        (void)swapchain->Present(0u, allow_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0u);
                    }
                }
                if (iv) iv->Release();
                if (ov) ov->Release();
            }
            back->Release();
        }
        if (release_tex) in_tex->Release();
    }

    void onVideoFrame(const uint8_t *annexb, size_t len, uint64_t pts_us,
                      MdVideoCodec codec, uint16_t w, uint16_t h, uint8_t flags) {
        if (closing.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lk(render_mu);
        if (closing.load(std::memory_order_acquire)) return;
        if (decoder.codec() != codec) {
            (void)decoder.init(device, codec, w, h);
            awaiting_keyframe.store(true, std::memory_order_release);
        }
        if (awaiting_keyframe.load(std::memory_order_acquire)) {
            if ((flags & MD_VIDEO_FLAG_KEYFRAME) == 0u) {
                if (session) {
                    uint64_t now_us = md_now_us();
                    uint64_t prev_us = last_idr_req_us.load(std::memory_order_relaxed);
                    if (now_us >= prev_us + 250000u &&
                        last_idr_req_us.compare_exchange_strong(prev_us, now_us, std::memory_order_acq_rel)) {
                        (void)fc_win_viewer_session_request_idr(session);
                    }
                }
                return;
            }
            awaiting_keyframe.store(false, std::memory_order_release);
        }
        IMFSample *sample = decoder.decode(annexb, len, pts_us);
        if (sample) {
            presentSample(sample);
            sample->Release();
            if (!first_frame.exchange(true, std::memory_order_acq_rel) && hwnd) {
                PostMessageW(hwnd, kWmViewerState, 1u, 0);
            }
        }
    }

    void toggleFullScreen(bool want) {
        if (!hwnd || want == fullscreen) return;
        if (want) {
            saved_style = (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE);
            GetWindowRect(hwnd, &saved_rect);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
            SetWindowLongPtrW(hwnd, GWL_STYLE, (LONG_PTR)(WS_POPUP | WS_VISIBLE));
            SetWindowPos(hwnd, HWND_TOP,
                         mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fullscreen = true;
            if (btn_fs) SetWindowTextW(btn_fs, L"Exit Full Screen");
        } else {
            SetWindowLongPtrW(hwnd, GWL_STYLE, (LONG_PTR)saved_style);
            SetWindowPos(hwnd, HWND_NOTOPMOST,
                         saved_rect.left, saved_rect.top,
                         saved_rect.right - saved_rect.left,
                         saved_rect.bottom - saved_rect.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fullscreen = false;
            if (btn_fs) SetWindowTextW(btn_fs, L"Full Screen");
        }
        layoutToolbar();
    }

    void layoutToolbar() {
        if (!hwnd || !toolbar_hwnd) return;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        int cw = rc.right - rc.left;
        int pill_w = std::min(920, std::max(680, cw - 32));
        int pill_h = 44;
        int px = std::max(8, (cw - pill_w) / 2);
        int py = toolbar_visible ? 12 : -60;
        SetWindowPos(toolbar_hwnd, HWND_TOP, px, py, pill_w, pill_h, SWP_NOACTIVATE);
        if (label_hwnd) SetWindowPos(label_hwnd, nullptr, 12, 10, pill_w - 504, 24, SWP_NOZORDER);
        if (btn_stream) SetWindowPos(btn_stream, nullptr, pill_w - 484, 6, 72, 32, SWP_NOZORDER);
        if (btn_audio) SetWindowPos(btn_audio, nullptr, pill_w - 404, 6, 88, 32, SWP_NOZORDER);
        if (btn_swap) SetWindowPos(btn_swap, nullptr, pill_w - 308, 6, 108, 32, SWP_NOZORDER);
        if (btn_fs) SetWindowPos(btn_fs, nullptr, pill_w - 192, 6, 94, 32, SWP_NOZORDER);
        if (btn_disc) SetWindowPos(btn_disc, nullptr, pill_w - 90, 6, 82, 32, SWP_NOZORDER);
        ShowWindow(toolbar_hwnd, toolbar_visible ? SW_SHOWNOACTIVATE : SW_HIDE);
    }

    void applyStreamConfig(bool reset_keyframe_wait) {
        if (!session) return;
        MdStreamConfig sc{};
        sc.target_width = cfg.target_width;
        sc.target_height = cfg.target_height;
        sc.target_fps = cfg.target_fps;
        sc.max_bitrate_kbps = cfg.max_bitrate_kbps;
        sc.codec = cfg.codec;
        sc.preset = cfg.preset;
        sc.hi_dpi = MD_STREAM_FLAG_HIDPI | MD_STREAM_FLAG_CLIENT_CURSOR |
                    (stream_audio.load(std::memory_order_acquire) ? MD_STREAM_FLAG_AUDIO : 0u);
        if (reset_keyframe_wait) {
            awaiting_keyframe.store(true, std::memory_order_release);
        }
        (void)fc_win_viewer_session_set_stream_config(session, &sc);
    }

    void setStreamAudio(bool enabled) {
        stream_audio.store(enabled, std::memory_order_release);
        cfg.stream_audio = enabled;
        if (enabled) audio_player.start(48000u);
        else audio_player.stop();
        if (btn_audio) SetWindowTextW(btn_audio, enabled ? L"Audio: On" : L"Audio: Off");
        applyStreamConfig(false);
    }

    void revealToolbar(bool auto_hide) {
        toolbar_visible = true;
        setCursorHidden(false);
        layoutToolbar();
        KillTimer(hwnd, kTimerHideBar);
        if (auto_hide) {
            SetTimer(hwnd, kTimerHideBar, 2200u, nullptr);
        }
    }

    void updateToolbarLabel() {
        if (!label_hwnd) return;
        std::wstring line;
        if (session) {
            MdTelemetrySnapshot snap{};
            fc_win_viewer_session_get_telemetry(session, &snap);
            if (snap.session_state == MD_STATE_CONNECTED) {
                char buf[160];
                const char *cstr = (snap.codec == MD_CODEC_HEVC) ? "HEVC" : "H.264";
                std::snprintf(buf, sizeof(buf), "%s   %.0f FPS  %.1f ms  %s  %ux%u",
                              host_display_name.c_str(),
                              (double)snap.fps_x10 / 10.0,
                              (double)snap.rtt_us / 1000.0,
                              cstr,
                              (unsigned)video_w.load(std::memory_order_relaxed),
                              (unsigned)video_h.load(std::memory_order_relaxed));
                line = utf8_to_wide(buf);
            } else {
                line = utf8_to_wide(host_display_name + "   " + status_text);
            }
        } else {
            line = utf8_to_wide(host_display_name + "   " + status_text);
        }
        SetWindowTextW(label_hwnd, line.c_str());
    }

    void teardown() {
        if (closing.exchange(true, std::memory_order_acq_rel)) return;
        audio_player.stop();
        setCursorHidden(false);
        releaseHeldKeys();
        if (hwnd) {
            KillTimer(hwnd, kTimerStats);
            KillTimer(hwnd, kTimerHideBar);
            RemoveClipboardFormatListener(hwnd);
        }
        if (session) {
            fc_win_viewer_session_disconnect(session);
        }
        if (connect_thread.joinable()) {
            connect_thread.join();
        }
        if (session) {
            fc_win_viewer_session_destroy(session);
            session = nullptr;
        }
        {
            std::lock_guard<std::mutex> lk(render_mu);
            decoder.reset();
            if (cpu_nv12) { cpu_nv12->Release(); cpu_nv12 = nullptr; }
            if (vp) { vp->Release(); vp = nullptr; }
            if (vp_enum) { vp_enum->Release(); vp_enum = nullptr; }
            if (swapchain) { swapchain->Release(); swapchain = nullptr; }
            if (video_ctx) { video_ctx->Release(); video_ctx = nullptr; }
            if (video_dev) { video_dev->Release(); video_dev = nullptr; }
            if (ctx) { ctx->Release(); ctx = nullptr; }
            if (device) { device->Release(); device = nullptr; }
        }
        if (mmcss_handle) { AvRevertMmThreadCharacteristics(mmcss_handle); mmcss_handle = nullptr; }
        if (remote_cursor) { DestroyIcon((HICON)remote_cursor); remote_cursor = nullptr; }
        has_client_cursor = false;
        if (ui_font) { DeleteObject(ui_font); ui_font = nullptr; }
        if (mono_font) { DeleteObject(mono_font); mono_font = nullptr; }
        if (pill_brush) { DeleteObject(pill_brush); pill_brush = nullptr; }
        if (ui_cb) {
            ui_cb(ui_ctx, false, "closed", nullptr);
            ui_cb = nullptr;
        }
    }
};

static std::map<std::string, FcWinViewerWindow *> g_win_viewers;

static void show_stream_menu(FcWinViewerWindow *win) {
    if (!win || !win->hwnd || !win->btn_stream || win->closing.load(std::memory_order_acquire)) {
        return;
    }
    HWND owner_hwnd = win->hwnd;
    std::string key_copy = win->server_key;
    KillTimer(owner_hwnd, kTimerHideBar);

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const bool is_native = (win->cfg.target_width == 0u && win->cfg.target_height == 0u);
    const bool is_2560 = (win->cfg.target_width == 2560u && win->cfg.target_height == 1600u);
    const bool is_1920 = (win->cfg.target_width == 1920u && win->cfg.target_height == 1080u);
    const bool hevc_ok = fc_win_decoder_supports_codec(MD_CODEC_HEVC);

    AppendMenuW(menu, (UINT)(MF_STRING | MF_DISABLED | MF_GRAYED), 0u, L"Resolution");
    AppendMenuW(menu, (UINT)(MF_STRING | (is_native ? MF_CHECKED : MF_UNCHECKED)),
                (UINT_PTR)kCmdResNative, L"Native");
    AppendMenuW(menu, (UINT)(MF_STRING | (is_2560 ? MF_CHECKED : MF_UNCHECKED)),
                (UINT_PTR)kCmdRes2560, L"2560 x 1600");
    AppendMenuW(menu, (UINT)(MF_STRING | (is_1920 ? MF_CHECKED : MF_UNCHECKED)),
                (UINT_PTR)kCmdRes1920, L"1920 x 1080");

    AppendMenuW(menu, (UINT)MF_SEPARATOR, 0u, nullptr);
    AppendMenuW(menu, (UINT)(MF_STRING | MF_DISABLED | MF_GRAYED), 0u, L"Frame Rate");
    AppendMenuW(menu, (UINT)(MF_STRING | (win->cfg.target_fps == 60u ? MF_CHECKED : MF_UNCHECKED)),
                (UINT_PTR)kCmdFps60, L"60 FPS");
    AppendMenuW(menu, (UINT)(MF_STRING | (win->cfg.target_fps == 120u ? MF_CHECKED : MF_UNCHECKED)),
                (UINT_PTR)kCmdFps120, L"120 FPS");

    AppendMenuW(menu, (UINT)MF_SEPARATOR, 0u, nullptr);
    AppendMenuW(menu, (UINT)(MF_STRING | MF_DISABLED | MF_GRAYED), 0u, L"Codec");
    UINT hevc_flags = (UINT)MF_STRING |
                      (UINT)(win->cfg.codec == MD_CODEC_HEVC ? MF_CHECKED : MF_UNCHECKED) |
                      (hevc_ok ? 0u : (UINT)(MF_DISABLED | MF_GRAYED));
    AppendMenuW(menu, hevc_flags, (UINT_PTR)kCmdCodecHevc, L"HEVC");
    AppendMenuW(menu, (UINT)(MF_STRING | (win->cfg.codec == MD_CODEC_H264 ? MF_CHECKED : MF_UNCHECKED)),
                (UINT_PTR)kCmdCodecH264, L"H.264");

    RECT brc{};
    GetWindowRect(win->btn_stream, &brc);
    BOOL raw_cmd = TrackPopupMenuEx(menu,
                                    (UINT)(TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD | TPM_NONOTIFY),
                                    (int)brc.left, (int)(brc.bottom + 4), owner_hwnd, nullptr);
    DestroyMenu(menu);

    /* Re-verify window liveness after nested TrackPopupMenuEx message loop. */
    if (!IsWindow(owner_hwnd)) return;
    auto live_it = g_win_viewers.find(key_copy);
    if (live_it == g_win_viewers.end() || live_it->second != win) return;
    if (win->closing.load(std::memory_order_acquire)) return;

    int cmd = (int)raw_cmd;
    bool changed = false;
    bool codec_changed = false;
    if (cmd == kCmdResNative) {
        if (win->cfg.target_width != 0u || win->cfg.target_height != 0u) {
            win->cfg.target_width = 0u;
            win->cfg.target_height = 0u;
            changed = true;
        }
    } else if (cmd == kCmdRes2560) {
        if (win->cfg.target_width != 2560u || win->cfg.target_height != 1600u) {
            win->cfg.target_width = 2560u;
            win->cfg.target_height = 1600u;
            changed = true;
        }
    } else if (cmd == kCmdRes1920) {
        if (win->cfg.target_width != 1920u || win->cfg.target_height != 1080u) {
            win->cfg.target_width = 1920u;
            win->cfg.target_height = 1080u;
            changed = true;
        }
    } else if (cmd == kCmdFps60) {
        if (win->cfg.target_fps != 60u) {
            win->cfg.target_fps = 60u;
            changed = true;
        }
    } else if (cmd == kCmdFps120) {
        if (win->cfg.target_fps != 120u) {
            win->cfg.target_fps = 120u;
            changed = true;
        }
    } else if (cmd == kCmdCodecHevc && hevc_ok) {
        if (win->cfg.codec != MD_CODEC_HEVC) {
            win->cfg.codec = MD_CODEC_HEVC;
            changed = true;
            codec_changed = true;
        }
    } else if (cmd == kCmdCodecH264) {
        if (win->cfg.codec != MD_CODEC_H264) {
            win->cfg.codec = MD_CODEC_H264;
            changed = true;
            codec_changed = true;
        }
    }

    if (changed) {
        win->applyStreamConfig(codec_changed);
    }
    if (win->first_frame.load(std::memory_order_relaxed)) {
        SetTimer(owner_hwnd, kTimerHideBar, 2200u, nullptr);
    }
    SetFocus(owner_hwnd);
}

static void win_ui_on_audio(void *ctx,
                            const uint8_t *audio_data,
                            size_t audio_len,
                            uint32_t seq,
                            uint64_t pts_us,
                            uint32_t sample_rate,
                            uint8_t channels,
                            uint8_t format,
                            uint16_t frame_samples) {
    (void)seq; (void)pts_us; (void)channels; (void)frame_samples;
    FcWinViewerWindow *win = (FcWinViewerWindow *)ctx;
    if (!win || win->closing.load(std::memory_order_acquire) ||
        !win->stream_audio.load(std::memory_order_acquire) ||
        !audio_data || audio_len == 0u || format != MD_AUDIO_FMT_PCM16) {
        return;
    }
    win->audio_player.enqueue(audio_data, audio_len, sample_rate);
}

static void win_ui_on_frame(void *ctx, const uint8_t *annexb, size_t len, uint32_t frame_id,
                            uint64_t pts_us, MdVideoCodec codec, uint16_t w, uint16_t h, uint8_t flags) {
    (void)frame_id;
    FcWinViewerWindow *win = (FcWinViewerWindow *)ctx;
    if (win) win->onVideoFrame(annexb, len, pts_us, codec, w, h, flags);
}

static void win_ui_on_state(void *ctx, const char *phase, const char *platform,
                            const char *host_name, const char *error_msg) {
    FcWinViewerWindow *win = (FcWinViewerWindow *)ctx;
    if (!win || win->closing.load(std::memory_order_acquire)) return;
    if (platform && platform[0]) {
        win->host_platform = platform;
        win->swap_ctrl_cmd.store(std::strcmp(platform, "darwin") == 0, std::memory_order_release);
    }
    if (host_name && host_name[0]) win->host_display_name = host_name;
    if (phase && std::strcmp(phase, "connected") == 0) win->status_text = "Connected";
    else if (phase && std::strcmp(phase, "reconnecting") == 0) win->status_text = "Reconnecting";
    else if (phase && std::strcmp(phase, "failed") == 0) win->status_text = error_msg ? error_msg : "Offline";
    if (win->hwnd) PostMessageW(win->hwnd, kWmViewerState, 0u, 0);
}

static void win_ui_on_clipboard(void *ctx, const char *utf8, size_t len) {
    FcWinViewerWindow *win = (FcWinViewerWindow *)ctx;
    if (!win || !win->sync_clipboard.load(std::memory_order_acquire) || !utf8 || len == 0u) return;
    std::string *copy = new std::string(utf8, len);
    if (!win->hwnd || !PostMessageW(win->hwnd, kWmViewerClipboard, 0u, reinterpret_cast<LPARAM>(copy))) {
        delete copy;
    }
}

static void win_ui_on_cursor_shape(void *ctx,
                                   bool visible,
                                   uint8_t fmt,
                                   uint16_t w,
                                   uint16_t h,
                                   uint16_t hx,
                                   uint16_t hy,
                                   uint32_t sid,
                                   const uint8_t *bgra,
                                   size_t bgra_len) {
    FcWinViewerWindow *win = (FcWinViewerWindow *)ctx;
    if (!win || win->closing.load(std::memory_order_acquire) || !win->hwnd) return;
    WinCursorShapePayload *p = new WinCursorShapePayload();
    p->visible = visible;
    p->fmt = fmt;
    p->width = w;
    p->height = h;
    p->hot_x = hx;
    p->hot_y = hy;
    p->shape_id = sid;
    if (bgra && bgra_len > 0u) {
        p->bgra.assign(bgra, bgra + bgra_len);
    }
    if (!PostMessageW(win->hwnd, kWmViewerCursorShape, 0u, reinterpret_cast<LPARAM>(p))) {
        delete p;
    }
}

static LRESULT CALLBACK toolbar_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    FcWinViewerWindow *win = reinterpret_cast<FcWinViewerWindow *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_ERASEBKGND: {
            HDC hdc = (HDC)wParam;
            RECT rc{};
            GetClientRect(hwnd, &rc);
            if (win && win->pill_brush) FillRect(hdc, &rc, win->pill_brush);
            HPEN pen = CreatePen(PS_SOLID, 1, RGB(31, 31, 31));
            HGDIOBJ oldp = SelectObject(hdc, pen);
            HGDIOBJ oldb = SelectObject(hdc, GetStockObject(NULL_BRUSH));
            Rectangle(hdc, rc.left, rc.top, rc.right, rc.bottom);
            SelectObject(hdc, oldb);
            SelectObject(hdc, oldp);
            DeleteObject(pen);
            return 1;
        }
        case WM_CTLCOLORSTATIC: {
            HDC hdc = (HDC)wParam;
            SetTextColor(hdc, RGB(237, 237, 237));
            SetBkColor(hdc, RGB(19, 19, 19));
            return (LRESULT)(win && win->pill_brush ? win->pill_brush : GetStockObject(BLACK_BRUSH));
        }
        case WM_COMMAND: {
            if (!win) break;
            int id = LOWORD(wParam);
            if (id == kCmdStreamMenu) {
                show_stream_menu(win);
            } else if (id == kCmdToggleAudio) {
                bool next = !win->stream_audio.load(std::memory_order_acquire);
                win->setStreamAudio(next);
                SetFocus(win->hwnd);
            } else if (id == kCmdToggleSwap) {
                bool next = !win->swap_ctrl_cmd.load(std::memory_order_acquire);
                win->swap_ctrl_cmd.store(next, std::memory_order_release);
                SetWindowTextW(win->btn_swap, next ? L"Ctrl=Cmd: On" : L"Ctrl=Cmd: Off");
                SetFocus(win->hwnd);
            } else if (id == kCmdToggleFullScreen) {
                win->toggleFullScreen(!win->fullscreen);
                SetFocus(win->hwnd);
            } else if (id == kCmdDisconnect) {
                DestroyWindow(win->hwnd);
            }
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static LRESULT CALLBACK viewer_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    FcWinViewerWindow *win = reinterpret_cast<FcWinViewerWindow *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW *cs = reinterpret_cast<CREATESTRUCTW *>(lParam);
        win = reinterpret_cast<FcWinViewerWindow *>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(win));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    if (!win) return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
        case WM_SIZE: {
            UINT w = LOWORD(lParam);
            UINT h = HIWORD(lParam);
            win->resizeSwapChain(w, h);
            win->layoutToolbar();
            return 0;
        }
        case WM_TIMER: {
            if (wParam == kTimerStats) {
                win->updateToolbarLabel();
            } else if (wParam == kTimerHideBar) {
                KillTimer(hwnd, kTimerHideBar);
                if (win->first_frame.load(std::memory_order_relaxed)) {
                    win->toolbar_visible = false;
                    win->layoutToolbar();
                }
            }
            return 0;
        }
        case kWmViewerState: {
            if (win->btn_swap) {
                SetWindowTextW(win->btn_swap, win->swap_ctrl_cmd.load() ? L"Ctrl=Cmd: On" : L"Ctrl=Cmd: Off");
            }
            win->updateToolbarLabel();
            if (wParam == 1u) {
                SetTimer(hwnd, kTimerHideBar, 2200u, nullptr);
            }
            return 0;
        }
        case kWmViewerClipboard: {
            std::string *text = reinterpret_cast<std::string *>(lParam);
            if (text) {
                (void)md_win_set_clipboard_text(text->data(), text->size());
                win->last_clip_seq.store(GetClipboardSequenceNumber(), std::memory_order_release);
                delete text;
            }
            return 0;
        }
        case kWmViewerCursorShape: {
            WinCursorShapePayload *p = reinterpret_cast<WinCursorShapePayload *>(lParam);
            if (p) {
                win->updateRemoteCursor(*p);
                delete p;
            }
            return 0;
        }
        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT && win->has_client_cursor &&
                win->pointer_in_video && !win->toolbar_visible && win->first_frame.load()) {
                if (win->remote_cursor_visible) {
                    SetCursor(win->remote_cursor
                                  ? win->remote_cursor
                                  : LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW)));
                } else {
                    SetCursor(nullptr);
                }
                return TRUE;
            }
            break;
        }
        case WM_CLIPBOARDUPDATE: {
            if (win->sync_clipboard.load(std::memory_order_acquire) && win->session && GetForegroundWindow() == hwnd) {
                DWORD seq = GetClipboardSequenceNumber();
                if (seq != win->last_clip_seq.exchange(seq, std::memory_order_acq_rel)) {
                    std::vector<char> buf(262145u, '\0');
                    size_t len = 0u;
                    if (md_win_get_clipboard_text(buf.data(), buf.size(), &len) == MD_OK && len > 0u) {
                        (void)fc_win_viewer_session_send_clipboard(win->session, buf.data(), len);
                    }
                }
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!win->tracking_mouse) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                TrackMouseEvent(&tme);
                win->tracking_mouse = true;
            }
            int x = GET_X_LPARAM(lParam);
            int y = GET_Y_LPARAM(lParam);
            if (y <= 6) {
                win->revealToolbar(true);
            }
            RECT rc{};
            GetClientRect(hwnd, &rc);
            double rx = 0, ry = 0, rw = 0, rh = 0;
            fc_win_viewer_compute_video_rect((double)(rc.right - rc.left), (double)(rc.bottom - rc.top),
                                             win->video_w.load(), win->video_h.load(), &rx, &ry, &rw, &rh);
            int32_t nx = 0, ny = 0;
            bool inside = fc_win_viewer_map_point((double)x, (double)y, rx, ry, rw, rh, &nx, &ny);
            win->pointer_in_video = inside;
            if (win->has_client_cursor) {
                win->setCursorHidden(false);
                if (inside && !win->toolbar_visible && win->first_frame.load()) {
                    SetCursor(win->remote_cursor_visible
                                  ? (win->remote_cursor
                                         ? win->remote_cursor
                                         : LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW)))
                                  : nullptr);
                } else {
                    SetCursor(LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW)));
                }
            } else {
                win->setCursorHidden(inside && !win->toolbar_visible && win->first_frame.load());
            }

            if (win->session) {
                MdMouseEvent ev{};
                ev.action = MD_MOUSE_MOVE_ABS;
                ev.button = MD_BTN_NONE;
                uint16_t unused = 0u;
                fc_win_viewer_translate_key(0u, current_win_modifiers(), win->swap_ctrl_cmd.load(), &unused, &ev.modifiers);
                ev.x = nx;
                ev.y = ny;
                (void)fc_win_viewer_session_send_mouse(win->session, &ev, true);
            }
            return 0;
        }
        case WM_MOUSELEAVE: {
            win->tracking_mouse = false;
            win->pointer_in_video = false;
            win->setCursorHidden(false);
            return 0;
        }
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: {
            SetFocus(hwnd);
            int x = GET_X_LPARAM(lParam);
            int y = GET_Y_LPARAM(lParam);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            double rx = 0, ry = 0, rw = 0, rh = 0;
            fc_win_viewer_compute_video_rect((double)(rc.right - rc.left), (double)(rc.bottom - rc.top),
                                             win->video_w.load(), win->video_h.load(), &rx, &ry, &rw, &rh);
            int32_t nx = 0, ny = 0;
            (void)fc_win_viewer_map_point((double)x, (double)y, rx, ry, rw, rh, &nx, &ny);

            MdMouseEvent ev{};
            bool is_up = (msg == WM_LBUTTONUP || msg == WM_RBUTTONUP || msg == WM_MBUTTONUP);
            ev.action = is_up ? MD_MOUSE_UP : MD_MOUSE_DOWN;
            ev.button = (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) ? MD_BTN_RIGHT :
                        (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) ? MD_BTN_MIDDLE : MD_BTN_LEFT;
            ev.click_count = (msg == WM_LBUTTONDBLCLK) ? 2u : 1u;
            uint16_t unused = 0u;
            fc_win_viewer_translate_key(0u, current_win_modifiers(), win->swap_ctrl_cmd.load(), &unused, &ev.modifiers);
            ev.x = nx;
            ev.y = ny;
            if (win->session) (void)fc_win_viewer_session_send_mouse(win->session, &ev, false);
            return 0;
        }
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            MdScrollEvent ev{};
            if (msg == WM_MOUSEWHEEL) ev.dy_px = (delta * 32) / WHEEL_DELTA;
            else ev.dx_px = -(delta * 32) / WHEEL_DELTA;
            uint16_t unused = 0u;
            fc_win_viewer_translate_key(0u, current_win_modifiers(), win->swap_ctrl_cmd.load(), &unused, &ev.modifiers);
            if (win->session && (ev.dx_px != 0 || ev.dy_px != 0)) {
                (void)fc_win_viewer_session_send_scroll(win->session, &ev);
            }
            return 0;
        }
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYUP: {
            bool is_down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
            uint8_t mods = current_win_modifiers();
            if (is_down && wParam == VK_ESCAPE && (mods & MD_MOD_CTRL) && (mods & MD_MOD_OPT)) {
                win->revealToolbar(true);
                return 0;
            }
            if (is_down && (wParam == VK_F11 || (wParam == VK_RETURN && (mods & MD_MOD_OPT)))) {
                win->toggleFullScreen(!win->fullscreen);
                return 0;
            }
            uint16_t raw_kc = 0u;
            if (fc_win_vk_to_mac_keycode((uint32_t)wParam, (uint32_t)lParam, &raw_kc)) {
                MdKeyEvent ev{};
                fc_win_viewer_translate_key(raw_kc, mods, win->swap_ctrl_cmd.load(), &ev.mac_keycode, &ev.modifiers);
                ev.is_down = is_down ? 1u : 0u;
                if (is_down) win->held_keys.insert(ev.mac_keycode);
                else win->held_keys.erase(ev.mac_keycode);
                if (win->session) (void)fc_win_viewer_session_send_key(win->session, &ev);
                return 0;
            }
            break;
        }
        case WM_KILLFOCUS: {
            win->setCursorHidden(false);
            win->releaseHeldKeys();
            return 0;
        }
        case WM_DESTROY: {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            if (win->toolbar_hwnd) {
                SetWindowLongPtrW(win->toolbar_hwnd, GWLP_USERDATA, 0);
            }
            auto it = g_win_viewers.find(win->server_key);
            if (it != g_win_viewers.end() && it->second == win) {
                g_win_viewers.erase(it);
            }
            bool any_left = !g_win_viewers.empty();
            FcWinViewerUiEventFn saved_cb = win->ui_cb;
            void *saved_ctx = win->ui_ctx;
            win->ui_cb = nullptr;
            win->teardown();
            if (saved_cb) {
                saved_cb(saved_ctx, any_left, any_left ? "connected" : "closed", nullptr);
            }
            delete win;
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} /* namespace */

bool fc_win_viewer_open_window(const FcWinViewerConfig *cfg,
                               FcWinViewerUiEventFn on_ui_event,
                               void *ui_ctx) {
    if (!cfg) return false;
    std::string key = cfg->server_id[0] ? std::string(cfg->server_id) : std::string(cfg->base_url);
    if (key.empty()) key = "default";
    auto existing_it = g_win_viewers.find(key);
    if (existing_it != g_win_viewers.end() && existing_it->second && existing_it->second->hwnd) {
        ShowWindow(existing_it->second->hwnd, SW_RESTORE);
        SetForegroundWindow(existing_it->second->hwnd);
        return true;
    }

    static bool classes_registered = false;
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    if (!classes_registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = viewer_wnd_proc;
        wc.hInstance = hinst;
        wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        wc.lpszClassName = L"FastControlWinViewerClass";
        RegisterClassExW(&wc);

        WNDCLASSEXW tbc{};
        tbc.cbSize = sizeof(tbc);
        tbc.lpfnWndProc = toolbar_wnd_proc;
        tbc.hInstance = hinst;
        tbc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        tbc.lpszClassName = L"FastControlWinToolbarClass";
        RegisterClassExW(&tbc);
        classes_registered = true;
    }

    FcWinViewerWindow *win = new FcWinViewerWindow();
    win->cfg = *cfg;
    if (win->cfg.target_width == 0u || win->cfg.target_height == 0u) {
        win->cfg.target_width = 0u;
        win->cfg.target_height = 0u;
    }
    if (win->cfg.target_fps == 0u) win->cfg.target_fps = 120u;
    if (win->cfg.max_bitrate_kbps == 0u) win->cfg.max_bitrate_kbps = 65000u;
    if (win->cfg.codec != MD_CODEC_H264 && win->cfg.codec != MD_CODEC_HEVC) {
        win->cfg.codec = fc_win_decoder_supports_codec(MD_CODEC_HEVC) ? MD_CODEC_HEVC : MD_CODEC_H264;
    }
    win->server_key = key;
    win->ui_cb = on_ui_event;
    win->ui_ctx = ui_ctx;
    win->host_display_name = cfg->host_name[0] ? cfg->host_name : "Computer";
    win->cursor_highlight.store(cfg->cursor_highlight, std::memory_order_relaxed);
    win->sync_clipboard.store(cfg->sync_clipboard, std::memory_order_relaxed);
    win->stream_audio.store(cfg->stream_audio, std::memory_order_relaxed);
    if (cfg->stream_audio) {
        win->audio_player.start(48000u);
    }
    win->last_clip_seq.store(GetClipboardSequenceNumber(), std::memory_order_relaxed);
    win->mmcss_handle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &win->mmcss_idx);

    std::wstring title = utf8_to_wide(win->host_display_name + " - Live Screen");
    win->hwnd = CreateWindowExW(0u, L"FastControlWinViewerClass", title.c_str(),
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                CW_USEDEFAULT, CW_USEDEFAULT, 1440, 900,
                                nullptr, nullptr, hinst, win);
    if (!win->hwnd) {
        delete win;
        return false;
    }

    BOOL dark = TRUE;
    (void)DwmSetWindowAttribute(win->hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));

    win->pill_brush = CreateSolidBrush(RGB(19, 19, 19));
    win->ui_font = CreateFontW(-14, 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    win->mono_font = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");

    win->toolbar_hwnd = CreateWindowExW(0u, L"FastControlWinToolbarClass", L"",
                                        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                                        12, 12, 700, 44, win->hwnd, nullptr, hinst, nullptr);
    SetWindowLongPtrW(win->toolbar_hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(win));

    win->label_hwnd = CreateWindowExW(0u, L"STATIC", L"Connecting",
                                      WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP,
                                      12, 10, 360, 24, win->toolbar_hwnd, nullptr, hinst, nullptr);
    SendMessageW(win->label_hwnd, WM_SETFONT, (WPARAM)win->mono_font, TRUE);

    win->btn_stream = CreateWindowExW(0u, L"BUTTON", L"Stream",
                                      WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                      204, 6, 72, 32, win->toolbar_hwnd, (HMENU)(INT_PTR)kCmdStreamMenu, hinst, nullptr);
    SendMessageW(win->btn_stream, WM_SETFONT, (WPARAM)win->ui_font, TRUE);

    win->btn_audio = CreateWindowExW(0u, L"BUTTON", cfg->stream_audio ? L"Audio: On" : L"Audio: Off",
                                     WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                     284, 6, 88, 32, win->toolbar_hwnd, (HMENU)(INT_PTR)kCmdToggleAudio, hinst, nullptr);
    SendMessageW(win->btn_audio, WM_SETFONT, (WPARAM)win->ui_font, TRUE);

    win->btn_swap = CreateWindowExW(0u, L"BUTTON", L"Ctrl=Cmd: On",
                                    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                    380, 6, 108, 32, win->toolbar_hwnd, (HMENU)(INT_PTR)kCmdToggleSwap, hinst, nullptr);
    SendMessageW(win->btn_swap, WM_SETFONT, (WPARAM)win->ui_font, TRUE);

    win->btn_fs = CreateWindowExW(0u, L"BUTTON", L"Full Screen",
                                  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                  496, 6, 94, 32, win->toolbar_hwnd, (HMENU)(INT_PTR)kCmdToggleFullScreen, hinst, nullptr);
    SendMessageW(win->btn_fs, WM_SETFONT, (WPARAM)win->ui_font, TRUE);

    win->btn_disc = CreateWindowExW(0u, L"BUTTON", L"Disconnect",
                                    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                    598, 6, 82, 32, win->toolbar_hwnd, (HMENU)(INT_PTR)kCmdDisconnect, hinst, nullptr);
    SendMessageW(win->btn_disc, WM_SETFONT, (WPARAM)win->ui_font, TRUE);

    (void)win->initD3D11(win->hwnd);
    AddClipboardFormatListener(win->hwnd);
    ShowWindow(win->hwnd, SW_SHOW);
    UpdateWindow(win->hwnd);
    if (cfg->open_fullscreen) {
        win->toggleFullScreen(true);
    }
    win->layoutToolbar();
    SetTimer(win->hwnd, kTimerStats, 500u, nullptr);

    if (on_ui_event) on_ui_event(ui_ctx, true, "connecting", nullptr);

    FcWinViewerCallbacks cbs{};
    cbs.user_ctx = win;
    cbs.on_frame = win_ui_on_frame;
    cbs.on_state = win_ui_on_state;
    cbs.on_clipboard = win_ui_on_clipboard;
    cbs.on_cursor_shape = win_ui_on_cursor_shape;
    cbs.on_audio = win_ui_on_audio;

    MdStatus st = fc_win_viewer_session_create(&win->cfg, &cbs, &win->session);
    if (st != MD_OK || !win->session) {
        DestroyWindow(win->hwnd);
        return false;
    }

    g_win_viewers[key] = win;
    FcWinViewerSession *sess = win->session;
    win->connect_thread = std::thread([sess]() {
        (void)fc_win_viewer_session_connect(sess);
    });
    return true;
}

void fc_win_viewer_close_window(void) {
    std::vector<HWND> hwnds;
    for (auto &kv : g_win_viewers) {
        if (kv.second && kv.second->hwnd) hwnds.push_back(kv.second->hwnd);
    }
    for (HWND h : hwnds) {
        DestroyWindow(h);
    }
}

bool fc_win_viewer_is_window_open(void) {
    return !g_win_viewers.empty();
}

void fc_win_viewer_set_cursor_highlight(bool enabled) {
    for (auto &kv : g_win_viewers) {
        if (kv.second) kv.second->cursor_highlight.store(enabled, std::memory_order_release);
    }
}

void fc_win_viewer_set_sync_clipboard(bool enabled) {
    for (auto &kv : g_win_viewers) {
        if (kv.second) kv.second->sync_clipboard.store(enabled, std::memory_order_release);
    }
}

void fc_win_viewer_set_stream_audio(bool enabled) {
    for (auto &kv : g_win_viewers) {
        if (kv.second) kv.second->setStreamAudio(enabled);
    }
}
