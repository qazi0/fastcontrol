/*
 * fastcontrol: Native Windows Desktop App Shell (Win32 + Static Edge WebView2)
 * Reuses embedded FastControl UI (web/) and opens native full-screen D3D11 Live Screen.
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
#include <winhttp.h>
#include <wincrypt.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shlwapi.h>
#include <shellapi.h>

#ifdef FC_HAVE_WEBVIEW2
#include <WebView2.h>
#endif

#include "md_win_internal.h"
#include "types.h"

#include <openssl/evp.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

static const wchar_t *kFcMainWindowClass = L"FastControlMainWindow";
static const wchar_t *kFcAppEntryUrlW = L"https://fcapp.local/index.html";
static const UINT WM_APP_EVAL_JS = WM_APP + 101u;
static const ULONG_PTR kCopyDataPairUrl = 0x46435052u; /* 'FCPR' */

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

/* =========================================================================
 * UTF-8 / UTF-16 / Base64 / URL / File Helpers
 * ========================================================================= */

static std::wstring to_wide(const std::string &s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0u, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    (void)MultiByteToWideChar(CP_UTF8, 0u, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static std::string to_utf8(const wchar_t *w, int wlen = -1) {
    if (!w || wlen == 0) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0u, w, wlen, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out((size_t)n, '\0');
    (void)WideCharToMultiByte(CP_UTF8, 0u, w, wlen, out.data(), n, nullptr, nullptr);
    if (wlen < 0 && !out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

static std::string base64_encode(const uint8_t *data, size_t len) {
    if (!data || len == 0u) return std::string();
    static const char kTab[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2u) / 3u) * 4u);
    for (size_t i = 0u; i < len; i += 3u) {
        uint32_t v = ((uint32_t)data[i]) << 16u;
        if (i + 1u < len) v |= ((uint32_t)data[i + 1u]) << 8u;
        if (i + 2u < len) v |= (uint32_t)data[i + 2u];
        out.push_back(kTab[(v >> 18u) & 0x3Fu]);
        out.push_back(kTab[(v >> 12u) & 0x3Fu]);
        out.push_back((i + 1u < len) ? kTab[(v >> 6u) & 0x3Fu] : '=');
        out.push_back((i + 2u < len) ? kTab[v & 0x3Fu] : '=');
    }
    return out;
}

static std::string base64_encode_str(const std::string &s) {
    return base64_encode(reinterpret_cast<const uint8_t *>(s.data()), s.size());
}

static bool base64_decode(const std::string &in, std::vector<uint8_t> *out) {
    if (!out) return false;
    out->clear();
    if (in.empty()) return true;
    static const int8_t kDec[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-2,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    out->reserve((in.size() * 3u) / 4u + 1u);
    uint32_t acc = 0u;
    int bits = 0;
    for (char ch : in) {
        if (ch == ' ' || ch == '\r' || ch == '\n' || ch == '\t') continue;
        int8_t v = kDec[(unsigned char)ch];
        if (v == -2) break;
        if (v < 0) return false;
        acc = (acc << 6u) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out->push_back((uint8_t)((acc >> (unsigned)bits) & 0xFFu));
        }
    }
    return true;
}

static std::string to_lower_ascii(std::string s) {
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return s;
}

static std::string trim_ascii(const std::string &s) {
    size_t a = 0u;
    while (a < s.size() && std::isspace((unsigned char)s[a])) a++;
    size_t b = s.size();
    while (b > a && std::isspace((unsigned char)s[b - 1u])) b--;
    return s.substr(a, b - a);
}

static std::string normalize_origin_str(const std::string &url_str) {
    if (url_str.empty()) return std::string();
    std::wstring wurl = to_wide(url_str);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = (DWORD)(sizeof(host) / sizeof(host[0]));
    if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0u, &uc)) {
        return std::string();
    }
    std::string scheme = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? "https" : "http";
    std::string h = to_lower_ascii(to_utf8(host));
    if (h.empty()) return std::string();
    int port = (uc.nPort > 0) ? (int)uc.nPort : ((scheme == "https") ? 443 : 80);
    char buf[320];
    std::snprintf(buf, sizeof(buf), "%s://%s:%d", scheme.c_str(), h.c_str(), port);
    return std::string(buf);
}

static std::string read_file_str_bounded(const char *path, size_t max_bytes) {
    if (!path || !path[0]) return std::string();
    uint8_t *raw = nullptr;
    size_t len = 0u;
    if (!read_file_bounded(path, max_bytes, &raw, &len) || !raw) {
        return std::string();
    }
    std::string s(reinterpret_cast<const char *>(raw), len);
    std::free(raw);
    return s;
}

static void write_file_str_0600(const char *path, const std::string &content) {
    if (!path || !path[0]) return;
    (void)write_file_atomic(path, content.data(), content.size(), 0600u);
}

static void ensure_dir_exists(const char *dir) {
    if (!dir || !dir[0]) return;
    std::wstring wd = to_wide(dir);
    (void)CreateDirectoryW(wd.c_str(), nullptr);
}

static std::string json_get_str_or(yyjson_val *obj, const char *key, const char *fallback = "") {
    if (!obj || !yyjson_is_obj(obj)) return fallback ? std::string(fallback) : std::string();
    yyjson_val *v = yyjson_obj_get(obj, key);
    const char *s = yyjson_get_str(v);
    return s ? std::string(s) : (fallback ? std::string(fallback) : std::string());
}

static bool json_get_bool_or(yyjson_val *obj, const char *key, bool fallback) {
    if (!obj || !yyjson_is_obj(obj)) return fallback;
    yyjson_val *v = yyjson_obj_get(obj, key);
    if (!v || !yyjson_is_bool(v)) return fallback;
    return yyjson_get_bool(v);
}

static bool parse_fastcontrol_pair_uri(const std::string &uri, std::string *out_intent_json) {
    if (!out_intent_json) return false;
    out_intent_json->clear();
    const char *prefix = "fastcontrol://pair?";
    if (uri.size() <= std::strlen(prefix)) return false;
    if (to_lower_ascii(uri.substr(0u, std::strlen(prefix))) != prefix) return false;
    std::string q = uri.substr(std::strlen(prefix));

    char p_url[512] = "";
    char p_tok[256] = "";
    char p_name[256] = "";
    char p_pin[128] = "";
    char p_alts[2048] = "";
    (void)query_get(q.c_str(), "url", p_url, sizeof(p_url));
    (void)query_get(q.c_str(), "t", p_tok, sizeof(p_tok));
    (void)query_get(q.c_str(), "name", p_name, sizeof(p_name));
    (void)query_get(q.c_str(), "pin", p_pin, sizeof(p_pin));
    (void)query_get(q.c_str(), "alts", p_alts, sizeof(p_alts));
    for (char *cp = p_name; *cp; ++cp) {
        if (*cp == '+') *cp = ' ';
    }
    if (!p_url[0] || !p_tok[0]) return false;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(nullptr);
    if (!doc) return false;
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "type", "pair");
    yyjson_mut_obj_add_str(doc, root, "url", p_url);
    yyjson_mut_obj_add_str(doc, root, "token", p_tok);
    yyjson_mut_obj_add_str(doc, root, "name", p_name);
    yyjson_mut_obj_add_str(doc, root, "pin", p_pin);
    yyjson_mut_val *alts_arr = yyjson_mut_arr(doc);
    if (p_alts[0]) {
        yyjson_doc *adoc = yyjson_read(p_alts, std::strlen(p_alts), 0);
        if (adoc) {
            yyjson_val *aroot = yyjson_doc_get_root(adoc);
            if (yyjson_is_arr(aroot)) {
                size_t idx = 0u, max_n = 0u;
                yyjson_val *val = nullptr;
                yyjson_arr_foreach(aroot, idx, max_n, val) {
                    const char *s = yyjson_get_str(val);
                    if (s && s[0]) yyjson_mut_arr_add_strcpy(doc, alts_arr, s);
                }
            }
            yyjson_doc_free(adoc);
        }
    }
    yyjson_mut_obj_add_val(doc, root, "alts", alts_arr);

    size_t jlen = 0u;
    char *jstr = yyjson_mut_to_str(doc, &jlen);
    yyjson_mut_doc_free(doc);
    if (!jstr) return false;
    out_intent_json->assign(jstr, jlen);
    std::free(jstr);
    return true;
}

static void register_fastcontrol_uri_scheme(void) {
    wchar_t exe_path[MAX_PATH * 2]{};
    DWORD n = GetModuleFileNameW(nullptr, exe_path, (DWORD)(sizeof(exe_path) / sizeof(exe_path[0])));
    if (n == 0u || n >= sizeof(exe_path) / sizeof(exe_path[0])) return;

    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\fastcontrol", 0u, nullptr,
                        0u, KEY_SET_VALUE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
        const wchar_t *desc = L"URL:FastControl Pairing Protocol";
        (void)RegSetValueExW(hKey, nullptr, 0u, REG_SZ,
                             reinterpret_cast<const BYTE *>(desc),
                             (DWORD)((std::wcslen(desc) + 1u) * sizeof(wchar_t)));
        const wchar_t *empty = L"";
        (void)RegSetValueExW(hKey, L"URL Protocol", 0u, REG_SZ,
                             reinterpret_cast<const BYTE *>(empty),
                             (DWORD)sizeof(wchar_t));
        RegCloseKey(hKey);
    }

    HKEY hCmd = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\fastcontrol\\shell\\open\\command",
                        0u, nullptr, 0u, KEY_SET_VALUE, nullptr, &hCmd, nullptr) == ERROR_SUCCESS) {
        std::wstring cmd = L"\"";
        cmd += exe_path;
        cmd += L"\" \"%1\"";
        (void)RegSetValueExW(hCmd, nullptr, 0u, REG_SZ,
                             reinterpret_cast<const BYTE *>(cmd.c_str()),
                             (DWORD)((cmd.size() + 1u) * sizeof(wchar_t)));
        RegCloseKey(hCmd);
    }
}

/* =========================================================================
 * Lightweight Zero-WRL COM Callback Wrapper For WebView2
 * ========================================================================= */

#ifdef FC_HAVE_WEBVIEW2

#define DEFINE_WV2_HANDLER_2(Name, Iface, T1, T2) \
template <typename TFunc> \
class Name final : public Iface { \
public: \
    explicit Name(TFunc fn) : ref_(1), fn_(std::move(fn)) {} \
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override { \
        if (!ppv) return E_POINTER; \
        if (riid == IID_IUnknown || riid == __uuidof(Iface)) { \
            *ppv = static_cast<Iface *>(this); AddRef(); return S_OK; \
        } \
        *ppv = nullptr; return E_NOINTERFACE; \
    } \
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); } \
    ULONG STDMETHODCALLTYPE Release() override { \
        ULONG r = (ULONG)InterlockedDecrement(&ref_); \
        if (r == 0u) delete this; \
        return r; \
    } \
    HRESULT STDMETHODCALLTYPE Invoke(T1 a1, T2 a2) override { return fn_(a1, a2); } \
private: \
    LONG ref_; \
    TFunc fn_; \
};

DEFINE_WV2_HANDLER_2(Wv2EnvHandler,
                     ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler,
                     HRESULT,
                     ICoreWebView2Environment *)
DEFINE_WV2_HANDLER_2(Wv2CtrlHandler,
                     ICoreWebView2CreateCoreWebView2ControllerCompletedHandler,
                     HRESULT,
                     ICoreWebView2Controller *)
DEFINE_WV2_HANDLER_2(Wv2ResHandler,
                     ICoreWebView2WebResourceRequestedEventHandler,
                     ICoreWebView2 *,
                     ICoreWebView2WebResourceRequestedEventArgs *)
DEFINE_WV2_HANDLER_2(Wv2MsgHandler,
                     ICoreWebView2WebMessageReceivedEventHandler,
                     ICoreWebView2 *,
                     ICoreWebView2WebMessageReceivedEventArgs *)
DEFINE_WV2_HANDLER_2(Wv2NavHandler,
                     ICoreWebView2NavigationCompletedEventHandler,
                     ICoreWebView2 *,
                     ICoreWebView2NavigationCompletedEventArgs *)

/* =========================================================================
 * Native SPKI-Pinned WinHTTP WebSocket Bridge
 * ========================================================================= */

struct WinWsPinCtx {
    char expected_pin[65];
    bool checked;
    bool mismatch;
};

static void CALLBACK win_ws_pin_cb(HINTERNET hInternet,
                                   DWORD_PTR dwContext,
                                   DWORD dwInternetStatus,
                                   LPVOID lpvStatusInformation,
                                   DWORD dwStatusInformationLength) {
    (void)lpvStatusInformation;
    (void)dwStatusInformationLength;
    if (dwInternetStatus != WINHTTP_CALLBACK_STATUS_SENDING_REQUEST) return;
    WinWsPinCtx *ctx = reinterpret_cast<WinWsPinCtx *>(dwContext);
    if (!ctx || ctx->checked || ctx->expected_pin[0] == '\0') return;

    PCCERT_CONTEXT cert_ctx = nullptr;
    DWORD sz = sizeof(cert_ctx);
    if (!WinHttpQueryOption(hInternet, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &cert_ctx, &sz) || !cert_ctx) {
        return;
    }
    ctx->checked = true;
    bool ok = fc_win_cert_der_matches_spki_pin(cert_ctx->pbCertEncoded,
                                               (size_t)cert_ctx->cbCertEncoded,
                                               ctx->expected_pin);
    CertFreeCertificateContext(cert_ctx);
    if (!ok) {
        ctx->mismatch = true;
        WinHttpCloseHandle(hInternet);
    }
}

struct FcWinApp;

struct WinRelaySocket {
    std::string id;
    FcWinApp *app = nullptr;
    std::atomic<bool> closed{false};
    std::mutex io_mu;
    HINTERNET h_session = nullptr;
    HINTERNET h_connect = nullptr;
    HINTERNET h_ws = nullptr;
    std::thread rx_thread;
};

/* =========================================================================
 * Injected JS Bridge (window.CodexAndroid + SPKI-Pinned window.fetch)
 * ========================================================================= */

static std::string build_win_bridge_js(const std::string &init_json) {
    std::string b64 = base64_encode_str(init_json);
    std::string js;
    js.reserve(b64.size() + 4096u);
    js += "(function(){\n";
    js += "  if (window.__fcWinBridgeInstalled) return;\n";
    js += "  window.__fcWinBridgeInstalled = true;\n";
    js += "  function b64ToStr(b64) {\n";
    js += "    const bin = atob(b64);\n";
    js += "    const bytes = new Uint8Array(bin.length);\n";
    js += "    for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);\n";
    js += "    return new TextDecoder('utf-8').decode(bytes);\n";
    js += "  }\n";
    js += "  function bytesToB64(u8) {\n";
    js += "    let bin = '';\n";
    js += "    const chunk = 0x8000;\n";
    js += "    for (let i = 0; i < u8.length; i += chunk) {\n";
    js += "      bin += String.fromCharCode.apply(null, u8.subarray(i, i + chunk));\n";
    js += "    }\n";
    js += "    return btoa(bin);\n";
    js += "  }\n";
    js += "  const init = JSON.parse(b64ToStr('";
    js += b64;
    js += "'));\n";
    js += "  let serversJson = JSON.stringify(init.servers || []);\n";
    js += "  let screenPrefsJson = JSON.stringify(init.screenPrefs || { openFullScreen: true, cursorHighlight: false, autoSyncClipboard: true, streamAudio: false });\n";
    js += "  let notifyPrefsJson = JSON.stringify(init.notifyPrefs || { completed: true, attention: true, failed: true });\n";
    js += "  let discoveredJson = '[]';\n";
    js += "  let pendingIntentJson = init.pendingIntent ? JSON.stringify(init.pendingIntent) : '';\n";
    js += "  let screenStateJson = JSON.stringify(init.screenState || { covered: false, phase: 'idle' });\n";
    js += "  let notifEnabled = true;\n";
    js += "  function post(msg) { try { window.chrome.webview.postMessage(msg); } catch {} }\n";
    js += "  window.CodexAndroid = {\n";
    js += "    clientPlatform: () => 'windows',\n";
    js += "    localServerId: () => init.localServerId || 'this-pc',\n";
    js += "    screenVersion: () => 2,\n";
    js += "    appVersion: () => init.appVersion || '1.0.0',\n";
    js += "    getServers: () => serversJson,\n";
    js += "    setServers: (j) => { serversJson = String(j || '[]'); post({ ch: 'fcNative', op: 'setServers', json: serversJson }); },\n";
    js += "    getScreenPrefs: () => screenPrefsJson,\n";
    js += "    setScreenPrefs: (j) => { screenPrefsJson = String(j || '{}'); post({ ch: 'fcNative', op: 'setScreenPrefs', json: screenPrefsJson }); },\n";
    js += "    getScreenState: () => screenStateJson,\n";
    js += "    getDiscoveredRelays: () => discoveredJson,\n";
    js += "    getNotificationPrefs: () => notifyPrefsJson,\n";
    js += "    setNotificationPrefs: (j) => { notifyPrefsJson = String(j || '{}'); post({ ch: 'fcNative', op: 'setNotificationPrefs', json: notifyPrefsJson }); },\n";
    js += "    notificationsEnabled: () => notifEnabled,\n";
    js += "    setNotifications: (on) => { notifEnabled = !!on; post({ ch: 'fcNative', op: 'setNotifications', on: !!on }); },\n";
    js += "    consumeLaunchIntent: () => { const cur = pendingIntentJson; pendingIntentJson = ''; return cur; },\n";
    js += "    prepareRelayPairing: (url, token, pin) => { post({ ch: 'fcNative', op: 'prepareRelayPairing', url: String(url||''), token: String(token||''), pin: String(pin||'') }); return true; },\n";
    js += "    clearRelayPairing: () => { post({ ch: 'fcNative', op: 'clearRelayPairing' }); },\n";
    js += "    openRelaySocket: (id, serverId, base) => { post({ ch: 'fcNative', op: 'openRelaySocket', id: String(id), serverId: String(serverId||''), base: String(base||'') }); },\n";
    js += "    sendRelaySocket: (id, text) => { post({ ch: 'fcNative', op: 'sendRelaySocket', id: String(id), text: String(text||'') }); },\n";
    js += "    closeRelaySocket: (id) => { post({ ch: 'fcNative', op: 'closeRelaySocket', id: String(id) }); },\n";
    js += "    openScreen: (j) => { post({ ch: 'fcNative', op: 'openScreen', json: String(j || '{}') }); },\n";
    js += "    copy: (text) => { post({ ch: 'fcNative', op: 'copy', text: String(text || '') }); },\n";
    js += "    vibrate: () => {},\n";
    js += "    setActiveThread: () => {},\n";
    js += "    setRunningServers: () => {}\n";
    js += "  };\n";
    js += "  window.__fcDeliverIntent = (b64) => {\n";
    js += "    pendingIntentJson = b64ToStr(b64);\n";
    js += "    if (typeof window.onAndroidIntent === 'function') window.onAndroidIntent();\n";
    js += "  };\n";
    js += "  window.__fcRelaySocketEvent = (b64) => {\n";
    js += "    try {\n";
    js += "      const ev = JSON.parse(b64ToStr(b64));\n";
    js += "      if (typeof window.onRelaySocket === 'function') window.onRelaySocket(ev);\n";
    js += "    } catch {}\n";
    js += "  };\n";
    js += "  window.__fcScreenStateEvent = (b64) => {\n";
    js += "    screenStateJson = b64ToStr(b64);\n";
    js += "    try {\n";
    js += "      const st = JSON.parse(screenStateJson);\n";
    js += "      if (typeof window.onScreenState === 'function') window.onScreenState(st);\n";
    js += "    } catch {}\n";
    js += "  };\n";
    js += "  const origFetch = window.fetch.bind(window);\n";
    js += "  const pendingFetches = new Map();\n";
    js += "  let nextFetchId = 1;\n";
    js += "  window.__fcFetchResolve = (b64) => {\n";
    js += "    let res;\n";
    js += "    try { res = JSON.parse(b64ToStr(b64)); } catch { return; }\n";
    js += "    const slot = pendingFetches.get(res.id);\n";
    js += "    if (!slot) return;\n";
    js += "    pendingFetches.delete(res.id);\n";
    js += "    if (res.error) { slot.reject(new TypeError(res.error)); return; }\n";
    js += "    let bodyBytes = new Uint8Array(0);\n";
    js += "    if (res.bodyBase64) {\n";
    js += "      const bin = atob(res.bodyBase64);\n";
    js += "      bodyBytes = new Uint8Array(bin.length);\n";
    js += "      for (let i = 0; i < bin.length; i++) bodyBytes[i] = bin.charCodeAt(i);\n";
    js += "    }\n";
    js += "    const hdrs = new Headers();\n";
    js += "    if (res.headers && typeof res.headers === 'object') {\n";
    js += "      for (const [k, v] of Object.entries(res.headers)) {\n";
    js += "        try { hdrs.set(k, String(v)); } catch {}\n";
    js += "      }\n";
    js += "    }\n";
    js += "    const st = Number(res.status) || 200;\n";
    js += "    const body = (st === 204 || st === 304) ? null : bodyBytes;\n";
    js += "    slot.resolve(new Response(body, { status: st, statusText: res.statusText || '', headers: hdrs }));\n";
    js += "  };\n";
    js += "  window.fetch = async function(input, initArg) {\n";
    js += "    const isReq = (typeof Request !== 'undefined' && input instanceof Request);\n";
    js += "    const urlStr = isReq ? input.url : String(input || '');\n";
    js += "    if (!/^https?:\\/\\//i.test(urlStr) || urlStr.startsWith('https://fcapp.local/')) return origFetch(input, initArg);\n";
    js += "    const opts = initArg || {};\n";
    js += "    const method = (opts.method || (isReq ? input.method : 'GET') || 'GET').toUpperCase();\n";
    js += "    const hdrObj = {};\n";
    js += "    const srcHdrs = opts.headers || (isReq ? input.headers : null);\n";
    js += "    if (srcHdrs) {\n";
    js += "      new Headers(srcHdrs).forEach((v, k) => { hdrObj[k] = v; });\n";
    js += "    }\n";
    js += "    let bodyB64 = '';\n";
    js += "    const rawBody = (opts.body !== undefined) ? opts.body : (isReq && method !== 'GET' && method !== 'HEAD' ? await input.clone().arrayBuffer() : null);\n";
    js += "    if (rawBody != null) {\n";
    js += "      if (typeof rawBody === 'string') {\n";
    js += "        bodyB64 = bytesToB64(new TextEncoder().encode(rawBody));\n";
    js += "      } else if (rawBody instanceof ArrayBuffer) {\n";
    js += "        bodyB64 = bytesToB64(new Uint8Array(rawBody));\n";
    js += "      } else if (ArrayBuffer.isView(rawBody)) {\n";
    js += "        bodyB64 = bytesToB64(new Uint8Array(rawBody.buffer, rawBody.byteOffset, rawBody.byteLength));\n";
    js += "      } else if (typeof Blob !== 'undefined' && rawBody instanceof Blob) {\n";
    js += "        bodyB64 = bytesToB64(new Uint8Array(await rawBody.arrayBuffer()));\n";
    js += "      }\n";
    js += "    }\n";
    js += "    const id = nextFetchId++;\n";
    js += "    return new Promise((resolve, reject) => {\n";
    js += "      if (opts.signal && opts.signal.aborted) { reject(new DOMException('Aborted', 'AbortError')); return; }\n";
    js += "      pendingFetches.set(id, { resolve, reject });\n";
    js += "      if (opts.signal) {\n";
    js += "        opts.signal.addEventListener('abort', () => {\n";
    js += "          if (pendingFetches.delete(id)) reject(new DOMException('Aborted', 'AbortError'));\n";
    js += "        }, { once: true });\n";
    js += "      }\n";
    js += "      try {\n";
    js += "        post({ ch: 'fcFetch', id, url: urlStr, method, headers: hdrObj, bodyBase64: bodyB64, pinExchange: !!opts.fcPinExchange });\n";
    js += "      } catch (e) {\n";
    js += "        pendingFetches.delete(id);\n";
    js += "        reject(e);\n";
    js += "      }\n";
    js += "    });\n";
    js += "  };\n";
    js += "})();\n";
    return js;
}

/* =========================================================================
 * Main Windows Desktop App Controller
 * ========================================================================= */

struct FcWinApp {
    Hub *hub = nullptr;
    ScreenHost *screen_host = nullptr;
    RelayConfig cfg{};

    char data_dir[560]{};
    char servers_path[600]{};
    char prefs_path[600]{};
    char notify_path[600]{};

    HWND hwnd = nullptr;
    ICoreWebView2Environment *env = nullptr;
    ICoreWebView2Controller *controller = nullptr;
    ICoreWebView2 *webview = nullptr;
    bool web_loaded = false;
    std::atomic<bool> destroyed{false};

    std::mutex state_mu;
    std::string servers_json = "[]";
    std::string prefs_json = "{\"openFullScreen\":true,\"cursorHighlight\":false,\"autoSyncClipboard\":true,\"streamAudio\":false}";
    std::string notify_json = "{\"completed\":true,\"attention\":true,\"failed\":true}";
    std::string pending_intent_json;
    std::string screen_state_json = "{\"covered\":false,\"phase\":\"idle\"}";
    std::map<std::string, std::string> pins_by_origin;
    std::string staged_origin;
    std::string staged_pin;

    std::mutex ws_mu;
    std::map<std::string, std::shared_ptr<WinRelaySocket>> sockets;

    void init_paths() {
        std::snprintf(data_dir, sizeof(data_dir), "%s\\.fastcontrol", cfg.home_dir);
        ensure_dir_exists(data_dir);
        std::snprintf(servers_path, sizeof(servers_path), "%s\\win-client-servers.json", data_dir);
        std::snprintf(prefs_path, sizeof(prefs_path), "%s\\win-client-prefs.json", data_dir);
        std::snprintf(notify_path, sizeof(notify_path), "%s\\win-client-notify.json", data_dir);
    }

    std::string load_local_token() const {
        if (cfg.token[0] != '\0') return std::string(cfg.token);
        std::string raw = read_file_str_bounded(cfg.token_file, 4096u);
        return trim_ascii(raw);
    }

    void load_persisted_state() {
        std::lock_guard<std::mutex> lk(state_mu);

        std::string sraw = read_file_str_bounded(servers_path, 262144u);
        if (!sraw.empty()) {
            yyjson_doc *doc = yyjson_read(sraw.data(), sraw.size(), 0);
            if (doc && yyjson_is_arr(yyjson_doc_get_root(doc))) {
                servers_json = sraw;
            }
            if (doc) yyjson_doc_free(doc);
        }

        std::string praw = read_file_str_bounded(prefs_path, 16384u);
        if (!praw.empty()) {
            yyjson_doc *doc = yyjson_read(praw.data(), praw.size(), 0);
            if (doc && yyjson_is_obj(yyjson_doc_get_root(doc))) {
                prefs_json = praw;
            }
            if (doc) yyjson_doc_free(doc);
        }

        std::string nraw = read_file_str_bounded(notify_path, 16384u);
        if (!nraw.empty()) {
            yyjson_doc *doc = yyjson_read(nraw.data(), nraw.size(), 0);
            if (doc && yyjson_is_obj(yyjson_doc_get_root(doc))) {
                notify_json = nraw;
            }
            if (doc) yyjson_doc_free(doc);
        }

        /* Auto-seed "This PC" on first launch if local token exists. */
        std::string local_tok = load_local_token();
        if (local_tok.size() >= 32u) {
            char local_url[96];
            std::snprintf(local_url, sizeof(local_url), "http://127.0.0.1:%d",
                          cfg.port > 0 ? cfg.port : DEFAULT_PORT);
            yyjson_doc *doc = yyjson_read(servers_json.data(), servers_json.size(), 0);
            bool already = false;
            if (doc && yyjson_is_arr(yyjson_doc_get_root(doc))) {
                size_t idx = 0u, max_n = 0u;
                yyjson_val *el = nullptr;
                yyjson_arr_foreach(yyjson_doc_get_root(doc), idx, max_n, el) {
                    std::string eu = json_get_str_or(el, "url");
                    std::string et = json_get_str_or(el, "token");
                    if (eu == local_url || et == local_tok) {
                        already = true;
                        break;
                    }
                }
            }
            if (!already) {
                yyjson_mut_doc *mdoc = doc ? yyjson_doc_mut_copy(doc, nullptr) : yyjson_mut_doc_new(nullptr);
                if (mdoc) {
                    yyjson_mut_val *arr = yyjson_mut_doc_get_root(mdoc);
                    if (!arr || !yyjson_mut_is_arr(arr)) {
                        arr = yyjson_mut_arr(mdoc);
                        yyjson_mut_doc_set_root(mdoc, arr);
                    }
                    yyjson_mut_val *entry = yyjson_mut_obj(mdoc);
                    yyjson_mut_obj_add_str(mdoc, entry, "id", "this-pc");
                    yyjson_mut_obj_add_strcpy(mdoc, entry, "url", local_url);
                    yyjson_mut_obj_add_strcpy(mdoc, entry, "token", local_tok.c_str());
                    const char *hname = cfg.host_name[0] ? cfg.host_name : "This PC";
                    yyjson_mut_obj_add_strcpy(mdoc, entry, "name", hname);
                    yyjson_mut_obj_add_bool(mdoc, entry, "custom", false);
                    yyjson_mut_obj_add_str(mdoc, entry, "pin", "");
                    yyjson_mut_obj_add_val(mdoc, entry, "alts", yyjson_mut_arr(mdoc));
                    yyjson_mut_arr_prepend(arr, entry);
                    size_t out_len = 0u;
                    char *out_str = yyjson_mut_to_str(mdoc, &out_len);
                    if (out_str) {
                        servers_json.assign(out_str, out_len);
                        std::free(out_str);
                        write_file_str_0600(servers_path, servers_json);
                    }
                    yyjson_mut_doc_free(mdoc);
                }
            }
            if (doc) yyjson_doc_free(doc);
        }

        if (cfg.launch_url[0] != '\0') {
            std::string intent;
            if (parse_fastcontrol_pair_uri(cfg.launch_url, &intent)) {
                pending_intent_json = intent;
            }
        }

        rebuild_pin_index_locked();
    }

    void rebuild_pin_index_locked() {
        pins_by_origin.clear();
        yyjson_doc *doc = yyjson_read(servers_json.data(), servers_json.size(), 0);
        if (!doc) return;
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (yyjson_is_arr(root)) {
            size_t idx = 0u, max_n = 0u;
            yyjson_val *s = nullptr;
            yyjson_arr_foreach(root, idx, max_n, s) {
                std::string pin = to_lower_ascii(json_get_str_or(s, "pin"));
                if (pin.size() != 64u) continue;
                std::string orig = normalize_origin_str(json_get_str_or(s, "url"));
                if (!orig.empty()) pins_by_origin[orig] = pin;
                yyjson_val *alts = yyjson_obj_get(s, "alts");
                if (alts && yyjson_is_arr(alts)) {
                    size_t aidx = 0u, amax = 0u;
                    yyjson_val *av = nullptr;
                    yyjson_arr_foreach(alts, aidx, amax, av) {
                        const char *as = yyjson_get_str(av);
                        if (as && as[0]) {
                            std::string ao = normalize_origin_str(as);
                            if (!ao.empty()) pins_by_origin[ao] = pin;
                        }
                    }
                }
            }
        }
        yyjson_doc_free(doc);
    }

    std::string expected_pin_for_url(const std::string &url_str) {
        std::string orig = normalize_origin_str(url_str);
        if (orig.empty() || orig.rfind("https://", 0u) != 0u) return std::string();
        std::lock_guard<std::mutex> lk(state_mu);
        auto it = pins_by_origin.find(orig);
        if (it != pins_by_origin.end()) return it->second;
        if (!staged_origin.empty() && staged_origin == orig && staged_pin.size() == 64u) {
            return staged_pin;
        }
        return std::string();
    }

    std::string detect_local_server_id_locked() const {
        std::string local_tok = load_local_token();
        yyjson_doc *doc = yyjson_read(servers_json.data(), servers_json.size(), 0);
        std::string found = "this-pc";
        if (doc && yyjson_is_arr(yyjson_doc_get_root(doc))) {
            size_t idx = 0u, max_n = 0u;
            yyjson_val *el = nullptr;
            yyjson_arr_foreach(yyjson_doc_get_root(doc), idx, max_n, el) {
                std::string eid = json_get_str_or(el, "id");
                std::string eu = json_get_str_or(el, "url");
                std::string et = json_get_str_or(el, "token");
                if (eid == "this-pc" ||
                    (local_tok.size() >= 32u && et == local_tok) ||
                    eu.rfind("http://127.0.0.1:", 0u) == 0u ||
                    eu.rfind("http://localhost:", 0u) == 0u) {
                    if (!eid.empty()) found = eid;
                    break;
                }
            }
        }
        if (doc) yyjson_doc_free(doc);
        return found;
    }

    std::string make_init_payload_json() {
        std::lock_guard<std::mutex> lk(state_mu);
        std::string lid = detect_local_server_id_locked();
        std::string out = "{";
        out += "\"appVersion\":\"" RELAY_VERSION_STR "\",";
        out += "\"localServerId\":\"" + lid + "\",";
        out += "\"servers\":" + servers_json + ",";
        out += "\"screenPrefs\":" + prefs_json + ",";
        out += "\"notifyPrefs\":" + notify_json + ",";
        out += "\"discovered\":[],";
        out += "\"pendingIntent\":" + (pending_intent_json.empty() ? std::string("null") : pending_intent_json) + ",";
        out += "\"screenState\":" + screen_state_json;
        out += "}";
        pending_intent_json.clear();
        return out;
    }

    void post_eval_js(const std::string &js_utf8) {
        if (destroyed.load(std::memory_order_acquire) || !hwnd) return;
        std::wstring *wjs = new std::wstring(to_wide(js_utf8));
        if (!PostMessageW(hwnd, WM_APP_EVAL_JS, 0u, reinterpret_cast<LPARAM>(wjs))) {
            delete wjs;
        }
    }

    void eval_b64_fn(const char *fn_name, const std::string &json_utf8) {
        std::string b64 = base64_encode_str(json_utf8);
        std::string js = "window.";
        js += fn_name;
        js += " && window.";
        js += fn_name;
        js += "('";
        js += b64;
        js += "');";
        post_eval_js(js);
    }

    void deliver_pair_uri(const std::string &uri) {
        std::string intent;
        if (!parse_fastcontrol_pair_uri(uri, &intent)) return;
        if (web_loaded) {
            eval_b64_fn("__fcDeliverIntent", intent);
        } else {
            std::lock_guard<std::mutex> lk(state_mu);
            pending_intent_json = intent;
        }
        if (hwnd) {
            if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
            SetForegroundWindow(hwnd);
        }
    }

    bool find_server_by_id(const std::string &server_id,
                           std::string *out_url,
                           std::string *out_token,
                           std::string *out_pin,
                           std::string *out_name) {
        std::lock_guard<std::mutex> lk(state_mu);
        yyjson_doc *doc = yyjson_read(servers_json.data(), servers_json.size(), 0);
        if (!doc) return false;
        bool ok = false;
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (yyjson_is_arr(root)) {
            size_t idx = 0u, max_n = 0u;
            yyjson_val *s = nullptr;
            yyjson_arr_foreach(root, idx, max_n, s) {
                if (json_get_str_or(s, "id") == server_id) {
                    if (out_url) *out_url = json_get_str_or(s, "url");
                    if (out_token) *out_token = json_get_str_or(s, "token");
                    if (out_pin) *out_pin = json_get_str_or(s, "pin");
                    if (out_name) *out_name = json_get_str_or(s, "name", "Computer");
                    ok = true;
                    break;
                }
            }
        }
        yyjson_doc_free(doc);
        return ok;
    }

    void handle_js_fetch(yyjson_val *root) {
        int64_t req_id = yyjson_get_sint(yyjson_obj_get(root, "id"));
        std::string url_str = json_get_str_or(root, "url");
        std::string method = json_get_str_or(root, "method", "GET");
        std::string body_b64 = json_get_str_or(root, "bodyBase64");
        bool pin_exchange = json_get_bool_or(root, "pinExchange", false);

        std::vector<std::pair<std::string, std::string>> hdrs;
        yyjson_val *hobj = yyjson_obj_get(root, "headers");
        if (hobj && yyjson_is_obj(hobj)) {
            size_t idx = 0u, max_n = 0u;
            yyjson_val *k = nullptr;
            yyjson_val *v = nullptr;
            yyjson_obj_foreach(hobj, idx, max_n, k, v) {
                const char *ks = yyjson_get_str(k);
                const char *vs = yyjson_get_str(v);
                if (ks && vs) hdrs.push_back({ks, vs});
            }
        }

        std::vector<uint8_t> body_bytes;
        if (!body_b64.empty()) {
            (void)base64_decode(body_b64, &body_bytes);
        }

        std::string expected_pin = expected_pin_for_url(url_str);
        bool allow_exchange = false;
        if (pin_exchange) {
            std::wstring wurl = to_wide(url_str);
            URL_COMPONENTS uc{};
            uc.dwStructSize = sizeof(uc);
            wchar_t path_buf[512]{};
            uc.lpszUrlPath = path_buf;
            uc.dwUrlPathLength = (DWORD)(sizeof(path_buf) / sizeof(path_buf[0]));
            if (WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0u, &uc) &&
                std::wcscmp(path_buf, L"/api/pair/exchange") == 0) {
                allow_exchange = true;
                expected_pin.clear();
            }
        }

        std::thread([this, req_id, url_str, method, hdrs = std::move(hdrs),
                     body_bytes = std::move(body_bytes), expected_pin, allow_exchange]() {
            if (destroyed.load(std::memory_order_acquire)) return;
            int status = 0;
            std::vector<std::pair<std::string, std::string>> resp_hdrs;
            std::string resp_body;
            char peer_pin[65] = "";
            std::string err;

            bool ok = fc_win_http_request_sync(url_str,
                                               method,
                                               hdrs,
                                               body_bytes.empty() ? nullptr : body_bytes.data(),
                                               body_bytes.size(),
                                               expected_pin.empty() ? nullptr : expected_pin.c_str(),
                                               allow_exchange,
                                               allow_exchange ? 10000u : 15000u,
                                               &status,
                                               &resp_hdrs,
                                               &resp_body,
                                               peer_pin,
                                               &err);
            if (destroyed.load(std::memory_order_acquire)) return;

            yyjson_mut_doc *mdoc = yyjson_mut_doc_new(nullptr);
            if (!mdoc) return;
            yyjson_mut_val *mroot = yyjson_mut_obj(mdoc);
            yyjson_mut_doc_set_root(mdoc, mroot);
            yyjson_mut_obj_add_sint(mdoc, mroot, "id", req_id);
            if (!ok) {
                yyjson_mut_obj_add_strcpy(mdoc, mroot, "error",
                                          err.empty() ? "Network Error" : err.c_str());
            } else {
                yyjson_mut_obj_add_int(mdoc, mroot, "status", status > 0 ? status : 200);
                yyjson_mut_obj_add_str(mdoc, mroot, "statusText", "");
                yyjson_mut_val *mh = yyjson_mut_obj(mdoc);
                for (const auto &kv : resp_hdrs) {
                    yyjson_mut_obj_add_strcpy(mdoc, mh, kv.first.c_str(), kv.second.c_str());
                }
                if (allow_exchange && std::strlen(peer_pin) == 64u) {
                    yyjson_mut_obj_add_strcpy(mdoc, mh, "X-FC-Peer-Pin", peer_pin);
                }
                yyjson_mut_obj_add_val(mdoc, mroot, "headers", mh);
                std::string rb64 = base64_encode_str(resp_body);
                yyjson_mut_obj_add_strcpy(mdoc, mroot, "bodyBase64", rb64.c_str());
            }
            size_t jlen = 0u;
            char *jstr = yyjson_mut_to_str(mdoc, &jlen);
            yyjson_mut_doc_free(mdoc);
            if (jstr) {
                eval_b64_fn("__fcFetchResolve", std::string(jstr, jlen));
                std::free(jstr);
            }
        }).detach();
    }

    void emit_ws_event(const std::string &sid, const char *ev_name,
                       const std::string *text = nullptr, int last_flag = -1) {
        yyjson_mut_doc *mdoc = yyjson_mut_doc_new(nullptr);
        if (!mdoc) return;
        yyjson_mut_val *mroot = yyjson_mut_obj(mdoc);
        yyjson_mut_doc_set_root(mdoc, mroot);
        yyjson_mut_obj_add_strcpy(mdoc, mroot, "id", sid.c_str());
        yyjson_mut_obj_add_str(mdoc, mroot, "event", ev_name);
        if (text) {
            yyjson_mut_obj_add_strn(mdoc, mroot, "text", text->data(), text->size());
        }
        if (last_flag >= 0) {
            yyjson_mut_obj_add_bool(mdoc, mroot, "last", last_flag != 0);
        }
        size_t jlen = 0u;
        char *jstr = yyjson_mut_to_str(mdoc, &jlen);
        yyjson_mut_doc_free(mdoc);
        if (jstr) {
            eval_b64_fn("__fcRelaySocketEvent", std::string(jstr, jlen));
            std::free(jstr);
        }
    }

    void close_relay_socket(const std::string &sid) {
        std::shared_ptr<WinRelaySocket> sock;
        {
            std::lock_guard<std::mutex> lk(ws_mu);
            auto it = sockets.find(sid);
            if (it == sockets.end()) return;
            sock = it->second;
            sockets.erase(it);
        }
        sock->closed.store(true, std::memory_order_release);
        HINTERNET hws = nullptr;
        {
            std::lock_guard<std::mutex> lk(sock->io_mu);
            hws = sock->h_ws;
        }
        if (hws) {
            (void)WinHttpWebSocketClose(hws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0u);
        }
        if (sock->rx_thread.joinable()) {
            if (sock->rx_thread.get_id() == std::this_thread::get_id()) {
                sock->rx_thread.detach();
            } else {
                sock->rx_thread.join();
            }
        }
    }

    void close_all_sockets() {
        std::vector<std::shared_ptr<WinRelaySocket>> list;
        {
            std::lock_guard<std::mutex> lk(ws_mu);
            for (auto &kv : sockets) list.push_back(kv.second);
            sockets.clear();
        }
        for (auto &sock : list) {
            sock->closed.store(true, std::memory_order_release);
            HINTERNET hws = nullptr;
            {
                std::lock_guard<std::mutex> lk(sock->io_mu);
                hws = sock->h_ws;
            }
            if (hws) {
                (void)WinHttpWebSocketClose(hws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0u);
            }
            if (sock->rx_thread.joinable()) sock->rx_thread.join();
        }
    }

    void open_relay_socket(const std::string &sid, const std::string &server_id, const std::string &base) {
        close_relay_socket(sid);

        std::string srv_url, token, pin, name;
        if (!find_server_by_id(server_id, &srv_url, &token, &pin, &name) || token.empty()) {
            emit_ws_event(sid, "close");
            return;
        }
        std::string eff_base = base.empty() ? srv_url : base;
        if (eff_base.empty()) {
            emit_ws_event(sid, "close");
            return;
        }

        std::string exp_pin = (pin.size() == 64u) ? to_lower_ascii(pin) : expected_pin_for_url(eff_base);

        auto sock = std::make_shared<WinRelaySocket>();
        sock->id = sid;
        sock->app = this;
        {
            std::lock_guard<std::mutex> lk(ws_mu);
            sockets[sid] = sock;
        }

        sock->rx_thread = std::thread([this, sock, eff_base, token, exp_pin]() {
            char enc_tok[512] = "";
            if (!url_encode(token.c_str(), enc_tok, sizeof(enc_tok))) {
                std::snprintf(enc_tok, sizeof(enc_tok), "%s", token.c_str());
            }
            std::string clean_base = eff_base;
            while (!clean_base.empty() && clean_base.back() == '/') clean_base.pop_back();
            if (clean_base.rfind("wss://", 0u) == 0u) {
                clean_base.replace(0u, 6u, "https://");
            } else if (clean_base.rfind("ws://", 0u) == 0u) {
                clean_base.replace(0u, 5u, "http://");
            }
            std::string full_url = clean_base + "/ws?t=" + enc_tok;

            std::wstring wurl = to_wide(full_url);
            URL_COMPONENTS uc{};
            uc.dwStructSize = sizeof(uc);
            wchar_t host_buf[256]{};
            wchar_t path_buf[1024]{};
            uc.lpszHostName = host_buf;
            uc.dwHostNameLength = (DWORD)(sizeof(host_buf) / sizeof(host_buf[0]));
            uc.lpszUrlPath = path_buf;
            uc.dwUrlPathLength = (DWORD)(sizeof(path_buf) / sizeof(path_buf[0]));

            bool connected = false;
            HINTERNET hSess = nullptr;
            HINTERNET hConn = nullptr;
            HINTERNET hReq = nullptr;
            HINTERNET hWs = nullptr;

            do {
                if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0u, &uc)) break;
                bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);

                hSess = WinHttpOpen(L"FastControl/1.0",
                                    WINHTTP_ACCESS_TYPE_NO_PROXY,
                                    WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS,
                                    0u);
                if (!hSess) break;
                WinHttpSetTimeouts(hSess, 10000, 10000, 15000, 0);

                hConn = WinHttpConnect(hSess, host_buf, uc.nPort, 0u);
                if (!hConn) break;

                hReq = WinHttpOpenRequest(hConn, L"GET", path_buf, nullptr,
                                          WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                          is_https ? WINHTTP_FLAG_SECURE : 0u);
                if (!hReq) break;

                WinWsPinCtx pin_ctx{};
                bool pinned = false;
                if (is_https && exp_pin.size() == 64u) {
                    std::memcpy(pin_ctx.expected_pin, exp_pin.c_str(), 65u);
                    DWORD sec_flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                                      SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                                      SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
                    WinHttpSetOption(hReq, WINHTTP_OPTION_SECURITY_FLAGS, &sec_flags, sizeof(sec_flags));
                    WinHttpSetStatusCallback(hReq, win_ws_pin_cb,
                                             WINHTTP_CALLBACK_FLAG_SEND_REQUEST, 0u);
                    pinned = true;
                }

                if (!WinHttpSetOption(hReq, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0u)) break;

                BOOL sent = WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0u,
                                               WINHTTP_NO_REQUEST_DATA, 0u, 0u,
                                               pinned ? (DWORD_PTR)&pin_ctx : 0u);
                if (pin_ctx.mismatch) {
                    hReq = nullptr; /* Closed in pin callback. */
                    break;
                }
                if (!sent || !WinHttpReceiveResponse(hReq, nullptr)) break;

                if (pinned && !pin_ctx.checked) {
                    PCCERT_CONTEXT cert_ctx = nullptr;
                    DWORD csz = sizeof(cert_ctx);
                    bool ok = false;
                    if (WinHttpQueryOption(hReq, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &cert_ctx, &csz) && cert_ctx) {
                        ok = fc_win_cert_der_matches_spki_pin(cert_ctx->pbCertEncoded,
                                                              (size_t)cert_ctx->cbCertEncoded,
                                                              pin_ctx.expected_pin);
                        CertFreeCertificateContext(cert_ctx);
                    }
                    if (!ok) break;
                }

                if (pinned) {
                    WinHttpSetStatusCallback(hReq, nullptr, 0u, 0u);
                }

                hWs = WinHttpWebSocketCompleteUpgrade(hReq, 0u);
                WinHttpCloseHandle(hReq);
                hReq = nullptr;
                if (!hWs) break;

                {
                    std::lock_guard<std::mutex> lk(sock->io_mu);
                    sock->h_session = hSess;
                    sock->h_connect = hConn;
                    sock->h_ws = hWs;
                }
                connected = true;
            } while (false);

            if (!connected) {
                if (hReq) {
                    WinHttpSetStatusCallback(hReq, nullptr, 0u, 0u);
                    WinHttpCloseHandle(hReq);
                }
                if (hConn) WinHttpCloseHandle(hConn);
                if (hSess) WinHttpCloseHandle(hSess);
                if (!destroyed.load(std::memory_order_acquire) && !sock->closed.load(std::memory_order_acquire)) {
                    emit_ws_event(sock->id, "close");
                }
                return;
            }

            if (!destroyed.load(std::memory_order_acquire) && !sock->closed.load(std::memory_order_acquire)) {
                emit_ws_event(sock->id, "open");
            }

            std::string accum;
            std::vector<uint8_t> buf(65536u);
            while (!destroyed.load(std::memory_order_acquire) && !sock->closed.load(std::memory_order_acquire)) {
                DWORD bytes_read = 0u;
                WINHTTP_WEB_SOCKET_BUFFER_TYPE btype = WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
                DWORD err = WinHttpWebSocketReceive(hWs, buf.data(), (DWORD)buf.size(), &bytes_read, &btype);
                if (err != NO_ERROR) break;
                if (btype == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) break;

                if (bytes_read > 0u) {
                    if (accum.size() + bytes_read > 8u * 1024u * 1024u) {
                        accum.clear();
                        break;
                    }
                    accum.append(reinterpret_cast<const char *>(buf.data()), bytes_read);
                }

                if (btype == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
                    btype == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
                    const size_t kChunk = 128u * 1024u;
                    if (accum.size() <= kChunk) {
                        emit_ws_event(sock->id, "message", &accum);
                    } else {
                        for (size_t off = 0u; off < accum.size(); off += kChunk) {
                            size_t len = std::min(kChunk, accum.size() - off);
                            std::string part = accum.substr(off, len);
                            bool last = (off + len >= accum.size());
                            emit_ws_event(sock->id, "chunk", &part, last ? 1 : 0);
                        }
                    }
                    accum.clear();
                }
            }

            {
                std::lock_guard<std::mutex> lk(sock->io_mu);
                sock->h_ws = nullptr;
                sock->h_connect = nullptr;
                sock->h_session = nullptr;
            }
            if (hWs) WinHttpCloseHandle(hWs);
            if (hConn) WinHttpCloseHandle(hConn);
            if (hSess) WinHttpCloseHandle(hSess);

            bool should_emit = false;
            {
                std::lock_guard<std::mutex> lk(ws_mu);
                auto it = sockets.find(sock->id);
                if (it != sockets.end() && it->second == sock) {
                    sockets.erase(it);
                    should_emit = true;
                }
            }
            if (should_emit && !destroyed.load(std::memory_order_acquire) &&
                !sock->closed.load(std::memory_order_acquire)) {
                emit_ws_event(sock->id, "close");
            }
        });
    }

    void send_relay_socket(const std::string &sid, const std::string &text) {
        std::shared_ptr<WinRelaySocket> sock;
        {
            std::lock_guard<std::mutex> lk(ws_mu);
            auto it = sockets.find(sid);
            if (it != sockets.end()) sock = it->second;
        }
        if (!sock || sock->closed.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lk(sock->io_mu);
        if (!sock->h_ws) return;
        (void)WinHttpWebSocketSend(sock->h_ws,
                                   WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                   const_cast<char *>(text.data()),
                                   (DWORD)text.size());
    }

    void handle_open_screen(const std::string &json_str) {
        yyjson_doc *doc = yyjson_read(json_str.data(), json_str.size(), 0);
        if (!doc) return;
        yyjson_val *root = yyjson_doc_get_root(doc);
        std::string server_id = json_get_str_or(root, "server");
        std::string base = json_get_str_or(root, "base");
        yyjson_doc_free(doc);

        std::string srv_url, token, pin, name;
        if (!find_server_by_id(server_id, &srv_url, &token, &pin, &name)) return;
        std::string eff_base = base.empty() ? srv_url : base;
        if (eff_base.empty() || token.empty()) return;

        bool open_fs = true;
        bool cursor_hl = false;
        bool sync_clip = true;
        bool stream_aud = false;
        {
            std::lock_guard<std::mutex> lk(state_mu);
            yyjson_doc *pdoc = yyjson_read(prefs_json.data(), prefs_json.size(), 0);
            if (pdoc) {
                yyjson_val *proot = yyjson_doc_get_root(pdoc);
                open_fs = json_get_bool_or(proot, "openFullScreen", true);
                cursor_hl = json_get_bool_or(proot, "cursorHighlight", false);
                sync_clip = json_get_bool_or(proot, "autoSyncClipboard", true);
                stream_aud = json_get_bool_or(proot, "streamAudio", false);
                yyjson_doc_free(pdoc);
            }
        }

        FcWinViewerConfig vcfg{};
        std::snprintf(vcfg.server_id, sizeof(vcfg.server_id), "%s", server_id.c_str());
        std::snprintf(vcfg.base_url, sizeof(vcfg.base_url), "%s", eff_base.c_str());
        std::snprintf(vcfg.token, sizeof(vcfg.token), "%s", token.c_str());
        if (pin.size() == 64u) {
            std::snprintf(vcfg.tls_pin, sizeof(vcfg.tls_pin), "%s", pin.c_str());
        }
        std::snprintf(vcfg.host_name, sizeof(vcfg.host_name), "%s", name.c_str());
        std::snprintf(vcfg.data_dir, sizeof(vcfg.data_dir), "%s", data_dir);

        int scr_w = GetSystemMetrics(SM_CXSCREEN);
        int scr_h = GetSystemMetrics(SM_CYSCREEN);
        vcfg.target_width = (uint16_t)std::max(1280, std::min(2560, scr_w > 0 ? scr_w : 1920));
        vcfg.target_height = (uint16_t)std::max(720, std::min(1440, scr_h > 0 ? scr_h : 1080));
        vcfg.target_fps = 120u;
        vcfg.max_bitrate_kbps = 50000u;
        vcfg.codec = fc_win_decoder_supports_codec(MD_CODEC_HEVC) ? MD_CODEC_HEVC : MD_CODEC_H264;
        vcfg.preset = MD_QUALITY_CRISP_TEXT;
        vcfg.open_fullscreen = open_fs;
        vcfg.cursor_highlight = cursor_hl;
        vcfg.sync_clipboard = sync_clip;
        vcfg.stream_audio = stream_aud;

        (void)fc_win_viewer_open_window(&vcfg, &FcWinApp::viewer_ui_cb, this);
    }

    static void viewer_ui_cb(void *ctx, bool covered, const char *phase, const char *err_msg) {
        FcWinApp *self = static_cast<FcWinApp *>(ctx);
        if (!self || self->destroyed.load(std::memory_order_acquire)) return;

        yyjson_mut_doc *mdoc = yyjson_mut_doc_new(nullptr);
        if (!mdoc) return;
        yyjson_mut_val *mroot = yyjson_mut_obj(mdoc);
        yyjson_mut_doc_set_root(mdoc, mroot);
        yyjson_mut_obj_add_bool(mdoc, mroot, "covered", covered);
        yyjson_mut_obj_add_strcpy(mdoc, mroot, "phase", (phase && phase[0]) ? phase : "idle");
        if (err_msg && err_msg[0]) {
            yyjson_mut_val *eobj = yyjson_mut_obj(mdoc);
            yyjson_mut_obj_add_strcpy(mdoc, eobj, "message", err_msg);
            yyjson_mut_obj_add_val(mdoc, mroot, "error", eobj);
        }
        size_t jlen = 0u;
        char *jstr = yyjson_mut_to_str(mdoc, &jlen);
        yyjson_mut_doc_free(mdoc);
        if (jstr) {
            std::string state(jstr, jlen);
            std::free(jstr);
            {
                std::lock_guard<std::mutex> lk(self->state_mu);
                self->screen_state_json = state;
            }
            self->eval_b64_fn("__fcScreenStateEvent", state);
        }
        if (!covered && self->hwnd && IsWindow(self->hwnd)) {
            SetForegroundWindow(self->hwnd);
        }
    }

    void handle_web_message(const std::string &json_utf8) {
        yyjson_doc *doc = yyjson_read(json_utf8.data(), json_utf8.size(), 0);
        if (!doc) return;
        yyjson_val *root = yyjson_doc_get_root(doc);
        if (!yyjson_is_obj(root)) {
            yyjson_doc_free(doc);
            return;
        }
        std::string ch = json_get_str_or(root, "ch");
        if (ch == "fcFetch") {
            handle_js_fetch(root);
            yyjson_doc_free(doc);
            return;
        }
        if (ch != "fcNative") {
            yyjson_doc_free(doc);
            return;
        }

        std::string op = json_get_str_or(root, "op");
        if (op == "setServers") {
            std::string j = json_get_str_or(root, "json", "[]");
            yyjson_doc *check = yyjson_read(j.data(), j.size(), 0);
            if (check && yyjson_is_arr(yyjson_doc_get_root(check))) {
                std::lock_guard<std::mutex> lk(state_mu);
                servers_json = j;
                write_file_str_0600(servers_path, j);
                rebuild_pin_index_locked();
            }
            if (check) yyjson_doc_free(check);
        } else if (op == "setScreenPrefs") {
            std::string j = json_get_str_or(root, "json", "{}");
            yyjson_doc *check = yyjson_read(j.data(), j.size(), 0);
            if (check && yyjson_is_obj(yyjson_doc_get_root(check))) {
                yyjson_val *pr = yyjson_doc_get_root(check);
                {
                    std::lock_guard<std::mutex> lk(state_mu);
                    prefs_json = j;
                    write_file_str_0600(prefs_path, j);
                }
                if (yyjson_obj_get(pr, "cursorHighlight")) {
                    fc_win_viewer_set_cursor_highlight(json_get_bool_or(pr, "cursorHighlight", false));
                }
                if (yyjson_obj_get(pr, "autoSyncClipboard")) {
                    fc_win_viewer_set_sync_clipboard(json_get_bool_or(pr, "autoSyncClipboard", true));
                }
                if (yyjson_obj_get(pr, "streamAudio")) {
                    fc_win_viewer_set_stream_audio(json_get_bool_or(pr, "streamAudio", false));
                }
            }
            if (check) yyjson_doc_free(check);
        } else if (op == "setNotificationPrefs") {
            std::string j = json_get_str_or(root, "json", "{}");
            yyjson_doc *check = yyjson_read(j.data(), j.size(), 0);
            if (check && yyjson_is_obj(yyjson_doc_get_root(check))) {
                std::lock_guard<std::mutex> lk(state_mu);
                notify_json = j;
                write_file_str_0600(notify_path, j);
            }
            if (check) yyjson_doc_free(check);
        } else if (op == "prepareRelayPairing") {
            std::string orig = normalize_origin_str(json_get_str_or(root, "url"));
            std::string pin = to_lower_ascii(json_get_str_or(root, "pin"));
            std::lock_guard<std::mutex> lk(state_mu);
            staged_origin = orig;
            staged_pin = (pin.size() == 64u) ? pin : std::string();
        } else if (op == "clearRelayPairing") {
            std::lock_guard<std::mutex> lk(state_mu);
            staged_origin.clear();
            staged_pin.clear();
        } else if (op == "openRelaySocket") {
            open_relay_socket(json_get_str_or(root, "id"),
                              json_get_str_or(root, "serverId"),
                              json_get_str_or(root, "base"));
        } else if (op == "sendRelaySocket") {
            send_relay_socket(json_get_str_or(root, "id"),
                              json_get_str_or(root, "text"));
        } else if (op == "closeRelaySocket") {
            close_relay_socket(json_get_str_or(root, "id"));
        } else if (op == "openScreen") {
            handle_open_screen(json_get_str_or(root, "json", "{}"));
        } else if (op == "copy") {
            std::string txt = json_get_str_or(root, "text");
            (void)md_win_set_clipboard_text(txt.data(), txt.size());
        }

        yyjson_doc_free(doc);
    }

    void resize_webview() {
        if (!controller || !hwnd) return;
        RECT rc{};
        if (GetClientRect(hwnd, &rc)) {
            (void)controller->put_Bounds(rc);
        }
    }

    void start_webview() {
        std::wstring user_data;
        wchar_t local_app[MAX_PATH * 2]{};
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, (DWORD)(sizeof(local_app) / sizeof(local_app[0])));
        if (n > 0u && n < sizeof(local_app) / sizeof(local_app[0])) {
            user_data = std::wstring(local_app) + L"\\FastControl";
            (void)CreateDirectoryW(user_data.c_str(), nullptr);
            user_data += L"\\WebView2";
        } else {
            user_data = to_wide(std::string(data_dir) + "\\webview2-profile");
        }

        auto *env_handler = new Wv2EnvHandler([this](HRESULT hr, ICoreWebView2Environment *created_env) -> HRESULT {
            if (FAILED(hr) || !created_env || destroyed.load(std::memory_order_acquire)) {
                MessageBoxW(hwnd,
                            L"Microsoft Edge WebView2 Runtime is required to run the FastControl desktop window.",
                            L"FastControl",
                            MB_OK | MB_ICONERROR);
                if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0u, 0);
                return S_OK;
            }
            env = created_env;
            env->AddRef();

            auto *ctrl_handler = new Wv2CtrlHandler([this](HRESULT chr, ICoreWebView2Controller *created_ctrl) -> HRESULT {
                if (FAILED(chr) || !created_ctrl || destroyed.load(std::memory_order_acquire)) {
                    if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0u, 0);
                    return S_OK;
                }
                controller = created_ctrl;
                controller->AddRef();
                (void)controller->get_CoreWebView2(&webview);
                if (!webview) {
                    if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0u, 0);
                    return S_OK;
                }

                ICoreWebView2Settings *settings = nullptr;
                if (SUCCEEDED(webview->get_Settings(&settings)) && settings) {
                    (void)settings->put_AreDefaultContextMenusEnabled(TRUE);
                    (void)settings->put_IsStatusBarEnabled(FALSE);
                    (void)settings->put_AreDevToolsEnabled(FALSE);
                    (void)settings->put_IsZoomControlEnabled(FALSE);
                    settings->Release();
                }

                resize_webview();
                (void)controller->put_IsVisible(TRUE);

                /* Intercept https://fcapp.local requests and serve directly from embedded webfs_lookup(). */
                (void)webview->AddWebResourceRequestedFilter(
                    L"https://fcapp.local/*",
                    COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);

                EventRegistrationToken tok{};
                auto *res_handler = new Wv2ResHandler([this](ICoreWebView2 * /*sender*/,
                                                             ICoreWebView2WebResourceRequestedEventArgs *args) -> HRESULT {
                    if (!args || !env) return S_OK;
                    ICoreWebView2WebResourceRequest *req = nullptr;
                    if (FAILED(args->get_Request(&req)) || !req) return S_OK;
                    LPWSTR uri_w = nullptr;
                    HRESULT uhr = req->get_Uri(&uri_w);
                    req->Release();
                    if (FAILED(uhr) || !uri_w) return S_OK;

                    std::string uri = to_utf8(uri_w);
                    CoTaskMemFree(uri_w);

                    std::string path = "/index.html";
                    const std::string origin = "https://fcapp.local";
                    if (uri.rfind(origin, 0u) == 0u) {
                        path = uri.substr(origin.size());
                        size_t qpos = path.find_first_of("?#");
                        if (qpos != std::string::npos) path.resize(qpos);
                        if (path.empty() || path == "/") path = "/index.html";
                    }

                    const uint8_t *bytes = nullptr;
                    size_t len = 0u;
                    const char *mime = nullptr;
                    if (!webfs_lookup(path.c_str(), &bytes, &len, &mime) || !bytes) {
                        ICoreWebView2WebResourceResponse *r404 = nullptr;
                        if (SUCCEEDED(env->CreateWebResourceResponse(
                                nullptr, 404, L"Not Found", L"Content-Type: text/plain\r\n", &r404)) && r404) {
                            (void)args->put_Response(r404);
                            r404->Release();
                        }
                        return S_OK;
                    }

                    IStream *stream = SHCreateMemStream(bytes, (UINT)len);
                    std::string hdrs = "Content-Type: ";
                    hdrs += (mime && mime[0]) ? mime : "application/octet-stream";
                    hdrs += "\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\n";
                    std::wstring whdrs = to_wide(hdrs);

                    ICoreWebView2WebResourceResponse *resp = nullptr;
                    if (SUCCEEDED(env->CreateWebResourceResponse(stream, 200, L"OK", whdrs.c_str(), &resp)) && resp) {
                        (void)args->put_Response(resp);
                        resp->Release();
                    }
                    if (stream) stream->Release();
                    return S_OK;
                });
                (void)webview->add_WebResourceRequested(res_handler, &tok);
                res_handler->Release();

                auto *msg_handler = new Wv2MsgHandler([this](ICoreWebView2 * /*sender*/,
                                                             ICoreWebView2WebMessageReceivedEventArgs *args) -> HRESULT {
                    if (!args) return S_OK;
                    LPWSTR json_w = nullptr;
                    if (SUCCEEDED(args->get_WebMessageAsJson(&json_w)) && json_w) {
                        std::string j = to_utf8(json_w);
                        CoTaskMemFree(json_w);
                        handle_web_message(j);
                    }
                    return S_OK;
                });
                (void)webview->add_WebMessageReceived(msg_handler, &tok);
                msg_handler->Release();

                auto *nav_handler = new Wv2NavHandler([this](ICoreWebView2 * /*sender*/,
                                                             ICoreWebView2NavigationCompletedEventArgs * /*args*/) -> HRESULT {
                    web_loaded = true;
                    return S_OK;
                });
                (void)webview->add_NavigationCompleted(nav_handler, &tok);
                nav_handler->Release();

                std::wstring bridge_w = to_wide(build_win_bridge_js(make_init_payload_json()));
                (void)webview->AddScriptToExecuteOnDocumentCreated(bridge_w.c_str(), nullptr);
                (void)webview->Navigate(kFcAppEntryUrlW);
                return S_OK;
            });

            HRESULT chr = env->CreateCoreWebView2Controller(hwnd, ctrl_handler);
            ctrl_handler->Release();
            if (FAILED(chr) && hwnd) {
                PostMessageW(hwnd, WM_CLOSE, 0u, 0);
            }
            return S_OK;
        });

        HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data.c_str(), nullptr, env_handler);
        env_handler->Release();
        if (FAILED(hr)) {
            MessageBoxW(hwnd,
                        L"Could not initialize Microsoft Edge WebView2 Runtime.",
                        L"FastControl",
                        MB_OK | MB_ICONERROR);
            if (hwnd) PostMessageW(hwnd, WM_CLOSE, 0u, 0);
        }
    }

    void cleanup() {
        destroyed.store(true, std::memory_order_release);
        fc_win_viewer_close_window();
        close_all_sockets();
        if (controller) {
            (void)controller->Close();
            controller->Release();
            controller = nullptr;
        }
        if (webview) {
            webview->Release();
            webview = nullptr;
        }
        if (env) {
            env->Release();
            env = nullptr;
        }
    }

    static LRESULT CALLBACK wnd_proc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
        FcWinApp *self = reinterpret_cast<FcWinApp *>(GetWindowLongPtrW(wnd, GWLP_USERDATA));
        switch (msg) {
            case WM_NCCREATE: {
                auto *cs = reinterpret_cast<CREATESTRUCTW *>(lp);
                SetWindowLongPtrW(wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
                return TRUE;
            }
            case WM_SIZE:
                if (self) self->resize_webview();
                return 0;
            case WM_GETMINMAXINFO: {
                auto *mmi = reinterpret_cast<MINMAXINFO *>(lp);
                if (mmi) {
                    mmi->ptMinTrackSize.x = 390;
                    mmi->ptMinTrackSize.y = 600;
                }
                return 0;
            }
            case WM_APP_EVAL_JS: {
                std::wstring *script = reinterpret_cast<std::wstring *>(lp);
                if (script) {
                    if (self && !self->destroyed.load(std::memory_order_acquire) && self->webview) {
                        (void)self->webview->ExecuteScript(script->c_str(), nullptr);
                    }
                    delete script;
                }
                return 0;
            }
            case WM_COPYDATA: {
                auto *cds = reinterpret_cast<const COPYDATASTRUCT *>(lp);
                if (self && cds && cds->dwData == kCopyDataPairUrl && cds->lpData && cds->cbData > 0u) {
                    std::string uri(reinterpret_cast<const char *>(cds->lpData), (size_t)cds->cbData);
                    self->deliver_pair_uri(uri);
                    return TRUE;
                }
                return FALSE;
            }
            case WM_CLOSE:
                DestroyWindow(wnd);
                return 0;
            case WM_DESTROY:
                if (self) self->cleanup();
                PostQuitMessage(0);
                return 0;
            default:
                return DefWindowProcW(wnd, msg, wp, lp);
        }
    }
};

#endif /* FC_HAVE_WEBVIEW2 */

/* =========================================================================
 * Public Entrypoint: host_run_desktop_app (include/types.h)
 * ========================================================================= */

extern "C" int host_run_desktop_app(Hub *hub, ScreenHost *sh, const RelayConfig *cfg) {
#ifndef FC_HAVE_WEBVIEW2
    (void)hub;
    (void)sh;
    (void)cfg;
    MessageBoxW(nullptr,
                L"This FastControl binary was built without embedded WebView2 UI support.",
                L"FastControl",
                MB_OK | MB_ICONINFORMATION);
    return 1;
#else
    /* Forward fastcontrol://pair?... links directly to an already-open FastControl window. */
    if (cfg && cfg->launch_url[0] != '\0') {
        HWND existing = FindWindowW(kFcMainWindowClass, nullptr);
        if (existing) {
            COPYDATASTRUCT cds{};
            cds.dwData = kCopyDataPairUrl;
            cds.cbData = (DWORD)std::strlen(cfg->launch_url);
            cds.lpData = const_cast<char *>(cfg->launch_url);
            (void)SendMessageW(existing, WM_COPYDATA, 0u, reinterpret_cast<LPARAM>(&cds));
            if (IsIconic(existing)) ShowWindow(existing, SW_RESTORE);
            SetForegroundWindow(existing);
            return 0;
        }
    }

    (void)SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool com_ok = SUCCEEDED(com_hr);

    register_fastcontrol_uri_scheme();

    FcWinApp app;
    app.hub = hub;
    app.screen_host = sh;
    if (cfg) {
        app.cfg = *cfg;
    } else {
        app.cfg.port = DEFAULT_PORT;
        const char *u = std::getenv("USERPROFILE");
        std::snprintf(app.cfg.home_dir, sizeof(app.cfg.home_dir), "%s", (u && u[0]) ? u : ".");
        std::snprintf(app.cfg.host_name, sizeof(app.cfg.host_name), "This PC");
        std::snprintf(app.cfg.token_file, sizeof(app.cfg.token_file), "%s\\.fastcontrol\\token", app.cfg.home_dir);
    }
    app.init_paths();
    app.load_persisted_state();

    HINSTANCE hinst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = FcWinApp::wnd_proc;
    wc.hInstance = hinst;
    wc.hIcon = LoadIconW(hinst, MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_APPLICATION));
    wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    wc.hbrBackground = CreateSolidBrush(RGB(14, 15, 18));
    wc.lpszClassName = kFcMainWindowClass;
    (void)RegisterClassExW(&wc);

    RECT wa{};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0u, &wa, 0u)) {
        wa.left = 0; wa.top = 0; wa.right = 1440; wa.bottom = 900;
    }
    int avail_w = std::max(800, (int)(wa.right - wa.left));
    int avail_h = std::max(600, (int)(wa.bottom - wa.top));
    int win_w = std::min(1320, (int)(avail_w * 0.90));
    int win_h = std::min(860, (int)(avail_h * 0.90));
    int win_x = wa.left + (avail_w - win_w) / 2;
    int win_y = wa.top + (avail_h - win_h) / 2;

    app.hwnd = CreateWindowExW(0u,
                               kFcMainWindowClass,
                               L"FastControl",
                               WS_OVERLAPPEDWINDOW,
                               win_x, win_y, win_w, win_h,
                               nullptr, nullptr, hinst, &app);
    if (!app.hwnd) {
        if (com_ok) CoUninitialize();
        return 1;
    }

    BOOL dark = TRUE;
    (void)DwmSetWindowAttribute(app.hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    ShowWindow(app.hwnd, SW_SHOW);
    UpdateWindow(app.hwnd);

    app.start_webview();

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0u, 0u) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (wc.hbrBackground) DeleteObject(wc.hbrBackground);
    if (com_ok) CoUninitialize();
    return 0;
#endif
}
