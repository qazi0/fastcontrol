/*
 * fastcontrol: Native Windows Input Injection, Cursor Sync, Window Management,
 * Win32 Clipboard (Text + PNG/DIB Image), And Dormant Host Action Stubs.
 *
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <dwmapi.h>
#include <objbase.h>
#include <wincodec.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "md_win_internal.h"
#include "types.h"

static INIT_ONCE g_win_init_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_input_lock;
static CRITICAL_SECTION g_clip_lock;

static uint32_t g_held_buttons_mask = 0u;
static std::set<WORD> g_held_vks;
static int64_t g_last_clip_seq = -1;
static double g_cursor_x = 0.0;
static double g_cursor_y = 0.0;
static bool g_cursor_valid = false;
static uint64_t g_last_cursor_move_us = 0u;

static BOOL CALLBACK init_once_cb(PINIT_ONCE /*once*/, PVOID /*param*/, PVOID * /*ctx*/) {
    InitializeCriticalSection(&g_input_lock);
    InitializeCriticalSection(&g_clip_lock);

    /* Enable Per-Monitor V2 DPI awareness so GetCursorPos, SendInput, and DwmGetWindowAttribute
     * match DXGI Desktop Duplication physical pixel coordinates (critical on 125%/150% displays). */
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    bool dpi_set = false;
    if (u32 != nullptr) {
        typedef BOOL (WINAPI *PFN_SetProcessDpiAwarenessContext)(DPI_AWARENESS_CONTEXT);
        auto fn = reinterpret_cast<PFN_SetProcessDpiAwarenessContext>(
            reinterpret_cast<void *>(GetProcAddress(u32, "SetProcessDpiAwarenessContext")));
        if (fn != nullptr) {
            if (fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE ||
                GetLastError() == ERROR_ACCESS_DENIED) {
                dpi_set = true;
            }
        }
    }
    if (!dpi_set) {
        (void)SetProcessDPIAware();
    }
    return TRUE;
}

static void ensure_win_init(void) {
    (void)InitOnceExecuteOnce(&g_win_init_once, init_once_cb, nullptr, nullptr);
}

static uint32_t button_to_mask(uint8_t button) {
    switch (button) {
        case MD_BTN_LEFT:   return (1u << 0);
        case MD_BTN_RIGHT:  return (1u << 1);
        case MD_BTN_MIDDLE: return (1u << 2);
        default:            return 0u;
    }
}

static RECT primary_monitor_rect(void) {
    POINT origin{0, 0};
    HMONITOR hmon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    if (hmon != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(hmon, &mi) != FALSE) {
            return mi.rcMonitor;
        }
    }
    RECT r{};
    r.left = 0;
    r.top = 0;
    r.right = std::max<LONG>(1, GetSystemMetrics(SM_CXSCREEN));
    r.bottom = std::max<LONG>(1, GetSystemMetrics(SM_CYSCREEN));
    return r;
}

static RECT virtual_desktop_rect(void) {
    RECT r{};
    r.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    r.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    LONG vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    LONG vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) {
        return primary_monitor_rect();
    }
    r.right = r.left + vw;
    r.bottom = r.top + vh;
    return r;
}

static bool lookup_hwnd_bounds(uint32_t window_id, RECT *out_rect) {
    if (window_id == 0u || !out_rect) {
        return false;
    }
    HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id));
    if (!IsWindow(hwnd)) {
        return false;
    }
    RECT r{};
    HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r));
    if (FAILED(hr) || (r.right - r.left) <= 1 || (r.bottom - r.top) <= 1) {
        if (GetWindowRect(hwnd, &r) == FALSE) {
            return false;
        }
    }
    if ((r.right - r.left) <= 1 || (r.bottom - r.top) <= 1) {
        return false;
    }
    *out_rect = r;
    return true;
}

static void pixel_to_vdesk_abs(double px, double py, LONG *out_ax, LONG *out_ay) {
    RECT vr = virtual_desktop_rect();
    double vw = std::max(1.0, (double)(vr.right - vr.left));
    double vh = std::max(1.0, (double)(vr.bottom - vr.top));
    double ax = std::floor(((px - (double)vr.left) + 0.5) * 65536.0 / vw);
    double ay = std::floor(((py - (double)vr.top) + 0.5) * 65536.0 / vh);
    ax = std::max(0.0, std::min(ax, 65535.0));
    ay = std::max(0.0, std::min(ay, 65535.0));
    *out_ax = (LONG)ax;
    *out_ay = (LONG)ay;
}

static void pixel_to_target_norm(double px,
                                 double py,
                                 const RECT &target_rect,
                                 uint16_t *out_nx,
                                 uint16_t *out_ny,
                                 uint16_t *out_disp_w,
                                 uint16_t *out_disp_h) {
    LONG rw = std::max<LONG>(1, target_rect.right - target_rect.left);
    LONG rh = std::max<LONG>(1, target_rect.bottom - target_rect.top);
    double nx = (px - (double)target_rect.left) / std::max(1.0, (double)rw - 1.0);
    double ny = (py - (double)target_rect.top) / std::max(1.0, (double)rh - 1.0);
    nx = std::max(0.0, std::min(nx, 1.0));
    ny = std::max(0.0, std::min(ny, 1.0));
    if (out_nx) *out_nx = (uint16_t)(nx * 65535.0 + 0.5);
    if (out_ny) *out_ny = (uint16_t)(ny * 65535.0 + 0.5);
    if (out_disp_w) *out_disp_w = (uint16_t)std::min<LONG>(65535, rw);
    if (out_disp_h) *out_disp_h = (uint16_t)std::min<LONG>(65535, rh);
}

static void send_vk_event(WORD vk, bool extended, bool is_down) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = (WORD)MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = 0u;
    if (extended) in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    if (!is_down) in.ki.dwFlags |= KEYEVENTF_KEYUP;
    (void)SendInput(1u, &in, sizeof(INPUT));
}

struct WinKeyMapping {
    WORD vk;
    bool extended;
};

static bool map_mac_keycode_to_win(uint16_t kc, WinKeyMapping *out) {
    WORD vk = 0u;
    bool ext = false;
    switch (kc) {
        case 0x00: vk = 'A'; break;
        case 0x01: vk = 'S'; break;
        case 0x02: vk = 'D'; break;
        case 0x03: vk = 'F'; break;
        case 0x04: vk = 'H'; break;
        case 0x05: vk = 'G'; break;
        case 0x06: vk = 'Z'; break;
        case 0x07: vk = 'X'; break;
        case 0x08: vk = 'C'; break;
        case 0x09: vk = 'V'; break;
        case 0x0B: vk = 'B'; break;
        case 0x0C: vk = 'Q'; break;
        case 0x0D: vk = 'W'; break;
        case 0x0E: vk = 'E'; break;
        case 0x0F: vk = 'R'; break;
        case 0x10: vk = 'Y'; break;
        case 0x11: vk = 'T'; break;
        case 0x12: vk = '1'; break;
        case 0x13: vk = '2'; break;
        case 0x14: vk = '3'; break;
        case 0x15: vk = '4'; break;
        case 0x16: vk = '6'; break;
        case 0x17: vk = '5'; break;
        case 0x18: vk = VK_OEM_PLUS; break;
        case 0x19: vk = '9'; break;
        case 0x1A: vk = '7'; break;
        case 0x1B: vk = VK_OEM_MINUS; break;
        case 0x1C: vk = '8'; break;
        case 0x1D: vk = '0'; break;
        case 0x1E: vk = VK_OEM_6; break;
        case 0x1F: vk = 'O'; break;
        case 0x20: vk = 'U'; break;
        case 0x21: vk = VK_OEM_4; break;
        case 0x22: vk = 'I'; break;
        case 0x23: vk = 'P'; break;
        case 0x24: vk = VK_RETURN; break;
        case 0x25: vk = 'L'; break;
        case 0x26: vk = 'J'; break;
        case 0x27: vk = VK_OEM_7; break;
        case 0x28: vk = 'K'; break;
        case 0x29: vk = VK_OEM_1; break;
        case 0x2A: vk = VK_OEM_5; break;
        case 0x2B: vk = VK_OEM_COMMA; break;
        case 0x2C: vk = VK_OEM_2; break;
        case 0x2D: vk = 'N'; break;
        case 0x2E: vk = 'M'; break;
        case 0x2F: vk = VK_OEM_PERIOD; break;
        case 0x30: vk = VK_TAB; break;
        case 0x31: vk = VK_SPACE; break;
        case 0x32: vk = VK_OEM_3; break;
        case 0x33: vk = VK_BACK; break;
        case 0x35: vk = VK_ESCAPE; break;
        case 0x36: vk = VK_RWIN; ext = true; break;
        case 0x37: vk = VK_LWIN; ext = true; break;
        case 0x38: vk = VK_LSHIFT; break;
        case 0x39: vk = VK_CAPITAL; break;
        case 0x3A: vk = VK_LMENU; break;
        case 0x3B: vk = VK_LCONTROL; break;
        case 0x3C: vk = VK_RSHIFT; break;
        case 0x3D: vk = VK_RMENU; ext = true; break;
        case 0x3E: vk = VK_RCONTROL; ext = true; break;
        case 0x41: vk = VK_DECIMAL; break;
        case 0x43: vk = VK_MULTIPLY; break;
        case 0x45: vk = VK_ADD; break;
        case 0x47: vk = VK_NUMLOCK; ext = true; break;
        case 0x4B: vk = VK_DIVIDE; ext = true; break;
        case 0x4C: vk = VK_RETURN; ext = true; break;
        case 0x4E: vk = VK_SUBTRACT; break;
        case 0x52: vk = VK_NUMPAD0; break;
        case 0x53: vk = VK_NUMPAD1; break;
        case 0x54: vk = VK_NUMPAD2; break;
        case 0x55: vk = VK_NUMPAD3; break;
        case 0x56: vk = VK_NUMPAD4; break;
        case 0x57: vk = VK_NUMPAD5; break;
        case 0x58: vk = VK_NUMPAD6; break;
        case 0x59: vk = VK_NUMPAD7; break;
        case 0x5B: vk = VK_NUMPAD8; break;
        case 0x5C: vk = VK_NUMPAD9; break;
        case 0x60: vk = VK_F5; break;
        case 0x61: vk = VK_F6; break;
        case 0x62: vk = VK_F7; break;
        case 0x63: vk = VK_F3; break;
        case 0x64: vk = VK_F8; break;
        case 0x65: vk = VK_F9; break;
        case 0x67: vk = VK_F11; break;
        case 0x6D: vk = VK_F10; break;
        case 0x6F: vk = VK_F12; break;
        case 0x73: vk = VK_HOME; ext = true; break;
        case 0x74: vk = VK_PRIOR; ext = true; break;
        case 0x75: vk = VK_DELETE; ext = true; break;
        case 0x76: vk = VK_F4; break;
        case 0x77: vk = VK_END; ext = true; break;
        case 0x78: vk = VK_F2; break;
        case 0x79: vk = VK_NEXT; ext = true; break;
        case 0x7A: vk = VK_F1; break;
        case 0x7B: vk = VK_LEFT; ext = true; break;
        case 0x7C: vk = VK_RIGHT; ext = true; break;
        case 0x7D: vk = VK_DOWN; ext = true; break;
        case 0x7E: vk = VK_UP; ext = true; break;
        default:   return false;
    }
    out->vk = vk;
    out->extended = ext;
    return true;
}

static bool is_modifier_vk(WORD vk) {
    return vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_SHIFT ||
           vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_CONTROL ||
           vk == VK_LMENU || vk == VK_RMENU || vk == VK_MENU ||
           vk == VK_LWIN || vk == VK_RWIN;
}

static MdStatus send_key_chord(const WORD *mods, const bool *mod_ext, size_t mod_count,
                               WORD key_vk, bool key_ext) {
    std::vector<INPUT> inputs;
    inputs.reserve(mod_count * 2u + 2u);

    auto push_vk = [&](WORD vk, bool ext, bool up) {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = vk;
        in.ki.wScan = (WORD)MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC);
        in.ki.dwFlags = (ext ? KEYEVENTF_EXTENDEDKEY : 0u) | (up ? KEYEVENTF_KEYUP : 0u);
        inputs.push_back(in);
    };

    for (size_t i = 0u; i < mod_count; ++i) {
        push_vk(mods[i], mod_ext[i], false);
    }
    push_vk(key_vk, key_ext, false);
    push_vk(key_vk, key_ext, true);
    for (size_t i = mod_count; i > 0u; --i) {
        push_vk(mods[i - 1u], mod_ext[i - 1u], true);
    }

    UINT sent = SendInput((UINT)inputs.size(), inputs.data(), sizeof(INPUT));
    return (sent == (UINT)inputs.size()) ? MD_OK : MD_ERR_IO;
}

static std::string wide_to_utf8(const wchar_t *wstr, int wlen = -1) {
    if (!wstr || wlen == 0) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0u, wstr, wlen, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out((size_t)n, '\0');
    (void)WideCharToMultiByte(CP_UTF8, 0u, wstr, wlen, out.data(), n, nullptr, nullptr);
    if (wlen < 0 && !out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}

static std::wstring utf8_to_wide(const char *utf8, size_t len) {
    if (!utf8 || len == 0u) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0u, utf8, (int)len, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring out((size_t)n, L'\0');
    (void)MultiByteToWideChar(CP_UTF8, 0u, utf8, (int)len, out.data(), n);
    return out;
}

static void copy_cstr(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0u) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = std::strlen(src);
    if (n >= cap) n = cap - 1u;
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool equals_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (std::tolower((unsigned char)*a) != std::tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return (*a == '\0' && *b == '\0');
}

static bool contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t hl = std::strlen(hay);
    size_t nl = std::strlen(needle);
    if (nl > hl) return false;
    for (size_t i = 0u; i + nl <= hl; ++i) {
        bool m = true;
        for (size_t j = 0u; j < nl; ++j) {
            if (std::tolower((unsigned char)hay[i + j]) != std::tolower((unsigned char)needle[j])) {
                m = false;
                break;
            }
        }
        if (m) return true;
    }
    return false;
}

static bool is_coding_app_win(const char *name) {
    static const char *const kApps[] = {
        "Code", "Cursor", "Antigravity", "WindowsTerminal", "wt", "powershell",
        "pwsh", "cmd", "devenv", "rider64", "idea64", "clion64", "pycharm64",
        "chrome", "msedge", "firefox", "brave", "arc", "claude", "slack",
        "wezterm-gui", "alacritty", "ghostty", "zed", "mintty", "bash"
    };
    for (size_t i = 0u; i < sizeof(kApps) / sizeof(kApps[0]); ++i) {
        if (equals_ci(name, kApps[i])) return true;
    }
    return contains_ci(name, "Code") || contains_ci(name, "Cursor") ||
           contains_ci(name, "Terminal") || contains_ci(name, "Claude") ||
           contains_ci(name, "Antigravity");
}

static bool is_excluded_owner_win(const char *name) {
    static const char *const kExcl[] = {
        "TextInputHost", "SearchHost", "ShellExperienceHost",
        "StartMenuExperienceHost", "LockApp", "fastcontrol"
    };
    for (size_t i = 0u; i < sizeof(kExcl) / sizeof(kExcl[0]); ++i) {
        if (equals_ci(name, kExcl[i])) return true;
    }
    return false;
}

static std::string query_process_basename(DWORD pid) {
    if (pid == 0u) return std::string();
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr) {
        return std::string();
    }
    wchar_t path[MAX_PATH * 2];
    DWORD sz = (DWORD)(sizeof(path) / sizeof(path[0]));
    std::string result;
    if (QueryFullProcessImageNameW(proc, 0u, path, &sz) != FALSE && sz > 0u) {
        const wchar_t *base = path;
        for (DWORD i = 0u; i < sz; ++i) {
            if (path[i] == L'\\' || path[i] == L'/') {
                base = path + i + 1u;
            }
        }
        result = wide_to_utf8(base);
        if (result.size() > 4u) {
            const char *tail = result.c_str() + (result.size() - 4u);
            if (equals_ci(tail, ".exe")) {
                result.resize(result.size() - 4u);
            }
        }
    }
    CloseHandle(proc);
    return result;
}

struct EnumWindowsCtx {
    HWND fg_hwnd;
    std::vector<MdWindowInfo> coding;
    std::vector<MdWindowInfo> other;
    uint32_t active_wid;
};

static BOOL CALLBACK enum_windows_cb(HWND hwnd, LPARAM lparam) {
    EnumWindowsCtx *ctx = reinterpret_cast<EnumWindowsCtx *>(lparam);
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return TRUE;
    }
    LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex_style & WS_EX_TOOLWINDOW) != 0 && (ex_style & WS_EX_APPWINDOW) == 0) {
        return TRUE;
    }
    DWORD cloaked = 0u;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0u) {
        return TRUE;
    }

    int tlen = GetWindowTextLengthW(hwnd);
    if (tlen <= 0) {
        return TRUE;
    }
    std::wstring wtitle((size_t)tlen + 1u, L'\0');
    int copied = GetWindowTextW(hwnd, wtitle.data(), tlen + 1);
    if (copied <= 0) {
        return TRUE;
    }
    wtitle.resize((size_t)copied);

    RECT r{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) {
        if (GetWindowRect(hwnd, &r) == FALSE) {
            return TRUE;
        }
    }
    LONG w = r.right - r.left;
    LONG h = r.bottom - r.top;
    if (w < 80 || h < 60) {
        return TRUE;
    }

    DWORD pid = 0u;
    (void)GetWindowThreadProcessId(hwnd, &pid);
    std::string app = query_process_basename(pid);
    if (app.empty()) {
        app = "Window";
    }
    if (is_excluded_owner_win(app.c_str())) {
        return TRUE;
    }

    std::string title = wide_to_utf8(wtitle.c_str(), (int)wtitle.size());
    if (title.empty()) {
        return TRUE;
    }

    MdWindowInfo item{};
    item.window_id = (uint32_t)(uintptr_t)hwnd;
    item.pid = (int32_t)pid;
    item.x = (int32_t)r.left;
    item.y = (int32_t)r.top;
    item.width = (uint16_t)std::min<LONG>(65535, w);
    item.height = (uint16_t)std::min<LONG>(65535, h);
    item.is_onscreen = 1u;
    item.is_focused = (hwnd == ctx->fg_hwnd) ? 1u : 0u;
    item.is_coding_app = is_coding_app_win(app.c_str()) ? 1u : 0u;
    copy_cstr(item.app_name, sizeof(item.app_name), app.c_str());
    copy_cstr(item.title, sizeof(item.title), title.c_str());

    if (item.is_focused != 0u && ctx->active_wid == 0u) {
        ctx->active_wid = item.window_id;
    }

    if (item.is_coding_app != 0u) {
        ctx->coding.push_back(item);
    } else {
        ctx->other.push_back(item);
    }
    return TRUE;
}

/* =========================================================================
 * Clipboard Helpers
 * ========================================================================= */

static bool open_clipboard_retry(void) {
    for (int i = 0; i < 6; ++i) {
        if (OpenClipboard(nullptr) != FALSE) {
            return true;
        }
        Sleep(5u);
    }
    return false;
}

static bool write_unicode_clipboard_locked(const std::wstring &wstr, bool mark_transient) {
    if (EmptyClipboard() == FALSE) {
        return false;
    }
    size_t bytes = (wstr.size() + 1u) * sizeof(wchar_t);
    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hmem == nullptr) {
        return false;
    }
    void *ptr = GlobalLock(hmem);
    if (!ptr) {
        GlobalFree(hmem);
        return false;
    }
    if (!wstr.empty()) {
        std::memcpy(ptr, wstr.data(), wstr.size() * sizeof(wchar_t));
    }
    reinterpret_cast<wchar_t *>(ptr)[wstr.size()] = L'\0';
    GlobalUnlock(hmem);

    if (SetClipboardData(CF_UNICODETEXT, hmem) == nullptr) {
        GlobalFree(hmem);
        return false;
    }

    if (mark_transient) {
        UINT fmt_excl = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
        if (fmt_excl != 0u) {
            HGLOBAL hm = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
            if (hm != nullptr) {
                DWORD *p = reinterpret_cast<DWORD *>(GlobalLock(hm));
                if (p) {
                    *p = 1u;
                    GlobalUnlock(hm);
                    if (SetClipboardData(fmt_excl, hm) == nullptr) GlobalFree(hm);
                } else {
                    GlobalFree(hm);
                }
            }
        }
        UINT fmt_hist = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
        if (fmt_hist != 0u) {
            HGLOBAL hm = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
            if (hm != nullptr) {
                DWORD *p = reinterpret_cast<DWORD *>(GlobalLock(hm));
                if (p) {
                    *p = 0u;
                    GlobalUnlock(hm);
                    if (SetClipboardData(fmt_hist, hm) == nullptr) GlobalFree(hm);
                } else {
                    GlobalFree(hm);
                }
            }
        }
    }
    return true;
}

static bool decode_image_to_dib_hglobal(const uint8_t *img_bytes, size_t len, HGLOBAL *out_dib) {
    *out_dib = nullptr;
    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool com_init = SUCCEEDED(com_hr);

    IWICImagingFactory *factory = nullptr;
    IWICStream *stream = nullptr;
    IWICBitmapDecoder *decoder = nullptr;
    IWICBitmapFrameDecode *frame = nullptr;
    IWICFormatConverter *conv = nullptr;
    bool ok = false;

    do {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    __uuidof(IWICImagingFactory),
                                    reinterpret_cast<void **>(&factory))) || !factory) {
            break;
        }
        if (FAILED(factory->CreateStream(&stream)) || !stream) break;
        if (FAILED(stream->InitializeFromMemory(const_cast<BYTE *>(img_bytes), (DWORD)len))) break;
        if (FAILED(factory->CreateDecoderFromStream(
                stream, nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) || !decoder) {
            break;
        }
        if (FAILED(decoder->GetFrame(0u, &frame)) || !frame) break;
        if (FAILED(factory->CreateFormatConverter(&conv)) || !conv) break;
        if (FAILED(conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA,
                                    WICBitmapDitherTypeNone, nullptr, 0.0,
                                    WICBitmapPaletteTypeCustom))) {
            break;
        }

        UINT w = 0u, h = 0u;
        if (FAILED(conv->GetSize(&w, &h)) || w == 0u || h == 0u || w > 8192u || h > 8192u) {
            break;
        }

        size_t stride = (size_t)w * 4u;
        size_t pixel_bytes = stride * (size_t)h;
        std::vector<uint8_t> topdown(pixel_bytes);
        if (FAILED(conv->CopyPixels(nullptr, (UINT)stride, (UINT)pixel_bytes, topdown.data()))) {
            break;
        }

        HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + pixel_bytes);
        if (!hmem) break;
        uint8_t *dst = reinterpret_cast<uint8_t *>(GlobalLock(hmem));
        if (!dst) {
            GlobalFree(hmem);
            break;
        }
        BITMAPINFOHEADER bih{};
        bih.biSize = sizeof(BITMAPINFOHEADER);
        bih.biWidth = (LONG)w;
        bih.biHeight = (LONG)h; /* Positive height = standard bottom-up CF_DIB */
        bih.biPlanes = 1u;
        bih.biBitCount = 32u;
        bih.biCompression = BI_RGB;
        bih.biSizeImage = (DWORD)pixel_bytes;
        std::memcpy(dst, &bih, sizeof(bih));

        uint8_t *pixels_dst = dst + sizeof(bih);
        for (UINT row = 0u; row < h; ++row) {
            std::memcpy(pixels_dst + (size_t)(h - 1u - row) * stride,
                        topdown.data() + (size_t)row * stride,
                        stride);
        }
        GlobalUnlock(hmem);
        *out_dib = hmem;
        ok = true;
    } while (false);

    if (conv) conv->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (stream) stream->Release();
    if (factory) factory->Release();
    if (com_init) CoUninitialize();
    return ok;
}

static bool clipboard_is_excluded_locked(void) {
    UINT fmt_excl = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    if (fmt_excl != 0u && IsClipboardFormatAvailable(fmt_excl) != FALSE) {
        return true;
    }
    UINT fmt_hist = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
    if (fmt_hist != 0u && IsClipboardFormatAvailable(fmt_hist) != FALSE) {
        HANDLE h = GetClipboardData(fmt_hist);
        if (h != nullptr) {
            DWORD *p = reinterpret_cast<DWORD *>(GlobalLock(h));
            bool disallow = (p != nullptr && *p == 0u);
            if (p) GlobalUnlock(h);
            if (disallow) return true;
        }
    }
    return false;
}

/* =========================================================================
 * Exported Windows Input / Window / Clipboard / Dormant Host API
 * ========================================================================= */

extern "C" {

void md_win_input_init(void) {
    ensure_win_init();
}

void md_win_wake_display(void) {
    ensure_win_init();
    (void)SetThreadExecutionState(ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = 0;
    in.mi.dy = 0;
    in.mi.dwFlags = MOUSEEVENTF_MOVE;
    (void)SendInput(1u, &in, sizeof(INPUT));
}

bool md_win_get_window_bounds(uint32_t window_id,
                              int32_t *out_left,
                              int32_t *out_top,
                              int32_t *out_right,
                              int32_t *out_bottom) {
    ensure_win_init();
    RECT r{};
    if (!lookup_hwnd_bounds(window_id, &r)) {
        return false;
    }
    if (out_left) *out_left = (int32_t)r.left;
    if (out_top) *out_top = (int32_t)r.top;
    if (out_right) *out_right = (int32_t)r.right;
    if (out_bottom) *out_bottom = (int32_t)r.bottom;
    return true;
}

MdStatus md_win_inject_mouse_ex(const MdMouseEvent *ev,
                                uint32_t focus_window_id,
                                bool cropped,
                                uint16_t *out_nx,
                                uint16_t *out_ny,
                                uint16_t *out_disp_w,
                                uint16_t *out_disp_h) {
    if (!ev) {
        return MD_ERR_INVALID_ARG;
    }
    ensure_win_init();

    EnterCriticalSection(&g_input_lock);

    uint64_t now_us = md_now_us();
    bool is_down = (ev->action == MD_MOUSE_DOWN || ev->action == MD_MOUSE_DOWN_AT_CURSOR);
    bool is_up = (ev->action == MD_MOUSE_UP || ev->action == MD_MOUSE_UP_AT_CURSOR);
    bool at_cursor = (ev->action == MD_MOUSE_DOWN_AT_CURSOR || ev->action == MD_MOUSE_UP_AT_CURSOR);

    RECT target_rect = primary_monitor_rect();
    if (cropped && focus_window_id != 0u) {
        RECT wr{};
        if (lookup_hwnd_bounds(focus_window_id, &wr)) {
            target_rect = wr;
        }
    }

    INPUT ins[2]{};
    UINT count = 0u;
    double committed_x = g_cursor_x;
    double committed_y = g_cursor_y;

    if (!at_cursor) {
        double target_x = 0.0;
        double target_y = 0.0;

        if (ev->action == MD_MOUSE_MOVE_REL) {
            POINT actual{};
            bool got_actual = (GetCursorPos(&actual) != FALSE);
            double cur_x = g_cursor_x;
            double cur_y = g_cursor_y;
            double dx_drift = got_actual ? ((double)actual.x - (double)std::llround(cur_x)) : 0.0;
            double dy_drift = got_actual ? ((double)actual.y - (double)std::llround(cur_y)) : 0.0;
            /* SendInput updates GetCursorPos asynchronously via win32k RIT; only treat > 4 px
             * drift as physical mouse movement once >= 50 ms have elapsed since our last move. */
            bool settled = (now_us > g_last_cursor_move_us + 50000ULL);
            bool phys_moved = got_actual && settled && ((dx_drift * dx_drift + dy_drift * dy_drift) > 16.0);
            if (!g_cursor_valid || now_us > g_last_cursor_move_us + 250000ULL || phys_moved) {
                if (got_actual) {
                    cur_x = (double)actual.x;
                    cur_y = (double)actual.y;
                }
            }
            cur_x += (double)ev->x / 16.0;
            cur_y += (double)ev->y / 16.0;

            RECT vr = virtual_desktop_rect();
            cur_x = std::max((double)vr.left, std::min(cur_x, (double)(vr.right - 1)));
            cur_y = std::max((double)vr.top, std::min(cur_y, (double)(vr.bottom - 1)));
            target_x = cur_x;
            target_y = cur_y;
        } else {
            double tw = std::max(1.0, (double)(target_rect.right - target_rect.left) - 1.0);
            double th = std::max(1.0, (double)(target_rect.bottom - target_rect.top) - 1.0);
            double nx = (double)std::max<int32_t>(0, std::min<int32_t>(ev->x, 65535)) / 65535.0;
            double ny = (double)std::max<int32_t>(0, std::min<int32_t>(ev->y, 65535)) / 65535.0;
            target_x = (double)target_rect.left + nx * tw;
            target_y = (double)target_rect.top + ny * th;
        }

        int ix = (int)std::llround(target_x);
        int iy = (int)std::llround(target_y);
        g_cursor_x = target_x;
        g_cursor_y = target_y;
        g_cursor_valid = true;
        g_last_cursor_move_us = now_us;
        committed_x = (double)ix;
        committed_y = (double)iy;

        /* Do NOT call SetCursorPos before SendInput: moving gptCursorAsync directly causes win32k
         * to see zero delta on the following SendInput and suppress WM_POINTERUPDATE / XAML drags. */
        LONG ax = 0, ay = 0;
        pixel_to_vdesk_abs((double)ix, (double)iy, &ax, &ay);
        ins[count].type = INPUT_MOUSE;
        ins[count].mi.dx = ax;
        ins[count].mi.dy = ay;
        ins[count].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE |
                                MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MOVE_NOCOALESCE;
        count++;
    } else {
        if (!g_cursor_valid || now_us > g_last_cursor_move_us + 250000ULL) {
            POINT actual{};
            if (GetCursorPos(&actual) != FALSE) {
                g_cursor_x = (double)actual.x;
                g_cursor_y = (double)actual.y;
                g_cursor_valid = true;
            }
        }
        committed_x = (double)std::llround(g_cursor_x);
        committed_y = (double)std::llround(g_cursor_y);
    }

    if (is_down) {
        uint8_t btn = (ev->button != MD_BTN_NONE) ? ev->button : MD_BTN_LEFT;
        g_held_buttons_mask |= button_to_mask(btn);
        ins[count].type = INPUT_MOUSE;
        if (btn == MD_BTN_RIGHT) ins[count].mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;
        else if (btn == MD_BTN_MIDDLE) ins[count].mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN;
        else ins[count].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
        count++;
    } else if (is_up) {
        uint8_t btn = ev->button;
        if (btn == MD_BTN_NONE) {
            if ((g_held_buttons_mask & button_to_mask(MD_BTN_LEFT)) != 0u) btn = MD_BTN_LEFT;
            else if ((g_held_buttons_mask & button_to_mask(MD_BTN_RIGHT)) != 0u) btn = MD_BTN_RIGHT;
            else if ((g_held_buttons_mask & button_to_mask(MD_BTN_MIDDLE)) != 0u) btn = MD_BTN_MIDDLE;
            else btn = MD_BTN_LEFT;
        }
        g_held_buttons_mask &= ~button_to_mask(btn);
        ins[count].type = INPUT_MOUSE;
        if (btn == MD_BTN_RIGHT) ins[count].mi.dwFlags = MOUSEEVENTF_RIGHTUP;
        else if (btn == MD_BTN_MIDDLE) ins[count].mi.dwFlags = MOUSEEVENTF_MIDDLEUP;
        else ins[count].mi.dwFlags = MOUSEEVENTF_LEFTUP;
        count++;
    }

    UINT sent = 0u;
    if (count > 0u) {
        sent = SendInput(count, ins, sizeof(INPUT));
    }

    if (out_nx || out_ny || out_disp_w || out_disp_h) {
        pixel_to_target_norm(committed_x, committed_y, target_rect,
                             out_nx, out_ny, out_disp_w, out_disp_h);
    }

    LeaveCriticalSection(&g_input_lock);
    return (count == 0u || sent == count) ? MD_OK : MD_ERR_IO;
}

MdStatus md_win_inject_mouse(const MdMouseEvent *ev, uint32_t focus_window_id, bool cropped) {
    return md_win_inject_mouse_ex(ev, focus_window_id, cropped, nullptr, nullptr, nullptr, nullptr);
}

bool md_win_get_cursor_norm_ex(uint32_t focus_window_id,
                               bool cropped,
                               uint16_t *out_nx,
                               uint16_t *out_ny,
                               uint16_t *out_disp_w,
                               uint16_t *out_disp_h) {
    if (!out_nx || !out_ny) {
        return false;
    }
    ensure_win_init();

    RECT target_rect = primary_monitor_rect();
    if (cropped && focus_window_id != 0u) {
        RECT wr{};
        if (lookup_hwnd_bounds(focus_window_id, &wr)) {
            target_rect = wr;
        }
    }
    LONG rw = target_rect.right - target_rect.left;
    LONG rh = target_rect.bottom - target_rect.top;
    if (rw <= 1 || rh <= 1) {
        return false;
    }

    EnterCriticalSection(&g_input_lock);
    uint64_t now_us = md_now_us();
    double px = 0.0;
    double py = 0.0;
    bool ok = false;
    if (g_cursor_valid && now_us <= g_last_cursor_move_us + 250000ULL) {
        px = (double)std::llround(g_cursor_x);
        py = (double)std::llround(g_cursor_y);
        ok = true;
    } else {
        POINT pt{};
        if (GetCursorPos(&pt) != FALSE) {
            px = (double)pt.x;
            py = (double)pt.y;
            ok = true;
        }
    }
    LeaveCriticalSection(&g_input_lock);
    if (!ok) {
        return false;
    }

    pixel_to_target_norm(px, py, target_rect, out_nx, out_ny, out_disp_w, out_disp_h);
    return true;
}

MdStatus md_win_inject_scroll(const MdScrollEvent *ev) {
    if (!ev) {
        return MD_ERR_INVALID_ARG;
    }
    ensure_win_init();

    INPUT ins[2]{};
    UINT count = 0u;
    if (ev->dy_px != 0) {
        int32_t v = ev->dy_px * 3;
        if (v > 0 && v < 12) v = 12;
        if (v < 0 && v > -12) v = -12;
        ins[count].type = INPUT_MOUSE;
        ins[count].mi.dwFlags = MOUSEEVENTF_WHEEL;
        ins[count].mi.mouseData = (DWORD)(LONG)v;
        count++;
    }
    if (ev->dx_px != 0) {
        int32_t h = -ev->dx_px * 3;
        if (h > 0 && h < 12) h = 12;
        if (h < 0 && h > -12) h = -12;
        ins[count].type = INPUT_MOUSE;
        ins[count].mi.dwFlags = MOUSEEVENTF_HWHEEL;
        ins[count].mi.mouseData = (DWORD)(LONG)h;
        count++;
    }
    if (count == 0u) {
        return MD_OK;
    }
    return (SendInput(count, ins, sizeof(INPUT)) == count) ? MD_OK : MD_ERR_IO;
}

MdStatus md_win_inject_key(const MdKeyEvent *ev) {
    if (!ev) {
        return MD_ERR_INVALID_ARG;
    }
    ensure_win_init();

    WinKeyMapping km{};
    if (!map_mac_keycode_to_win(ev->mac_keycode, &km)) {
        return MD_ERR_UNSUPPORTED;
    }

    EnterCriticalSection(&g_input_lock);

    /* Apply transient modifiers for non-modifier key down/up events (e.g. Android MacKeysTray). */
    std::vector<WinKeyMapping> transient_mods;
    if (!is_modifier_vk(km.vk) && ev->modifiers != 0u) {
        auto maybe_mod = [&](uint8_t bit, WORD mvk, bool mext) {
            if ((ev->modifiers & bit) != 0u && g_held_vks.find(mvk) == g_held_vks.end()) {
                transient_mods.push_back({mvk, mext});
            }
        };
        maybe_mod(MD_MOD_SHIFT, VK_LSHIFT, false);
        maybe_mod(MD_MOD_CTRL, VK_LCONTROL, false);
        maybe_mod(MD_MOD_OPT, VK_LMENU, false);
        maybe_mod(MD_MOD_CMD, VK_LWIN, true);
    }

    bool down = (ev->is_down != 0u);
    if (down) {
        for (const auto &m : transient_mods) {
            send_vk_event(m.vk, m.extended, true);
        }
        g_held_vks.insert(km.vk);
        send_vk_event(km.vk, km.extended, true);
        for (size_t i = transient_mods.size(); i > 0u; --i) {
            send_vk_event(transient_mods[i - 1u].vk, transient_mods[i - 1u].extended, false);
        }
    } else {
        g_held_vks.erase(km.vk);
        send_vk_event(km.vk, km.extended, false);
    }

    LeaveCriticalSection(&g_input_lock);
    return MD_OK;
}

MdStatus md_win_inject_text(const char *utf8_text, size_t len) {
    if (!utf8_text || len == 0u) {
        return MD_ERR_INVALID_ARG;
    }
    ensure_win_init();

    std::wstring wstr = utf8_to_wide(utf8_text, len);
    if (wstr.empty()) {
        return MD_ERR_INVALID_ARG;
    }

    std::vector<INPUT> ins;
    ins.reserve(wstr.size() * 2u);

    for (size_t i = 0u; i < wstr.size(); ++i) {
        wchar_t ch = wstr[i];
        if (ch == L'\r' || ch == L'\n') {
            if (ch == L'\r' && i + 1u < wstr.size() && wstr[i + 1u] == L'\n') {
                ++i;
            }
            INPUT d{}, u{};
            d.type = INPUT_KEYBOARD;
            d.ki.wVk = VK_RETURN;
            d.ki.wScan = (WORD)MapVirtualKeyW(VK_RETURN, MAPVK_VK_TO_VSC);
            u = d;
            u.ki.dwFlags = KEYEVENTF_KEYUP;
            ins.push_back(d);
            ins.push_back(u);
            continue;
        }
        if (ch == L'\t') {
            INPUT d{}, u{};
            d.type = INPUT_KEYBOARD;
            d.ki.wVk = VK_TAB;
            d.ki.wScan = (WORD)MapVirtualKeyW(VK_TAB, MAPVK_VK_TO_VSC);
            u = d;
            u.ki.dwFlags = KEYEVENTF_KEYUP;
            ins.push_back(d);
            ins.push_back(u);
            continue;
        }
        INPUT d{}, u{};
        d.type = INPUT_KEYBOARD;
        d.ki.wVk = 0u;
        d.ki.wScan = (WORD)ch;
        d.ki.dwFlags = KEYEVENTF_UNICODE;
        u = d;
        u.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        ins.push_back(d);
        ins.push_back(u);
    }

    if (ins.empty()) {
        return MD_OK;
    }
    UINT sent = SendInput((UINT)ins.size(), ins.data(), sizeof(INPUT));
    return (sent == (UINT)ins.size()) ? MD_OK : MD_ERR_IO;
}

MdStatus md_win_inject_macro(MdMacroKind kind) {
    ensure_win_init();
    const WORD ctrl[1] = {VK_LCONTROL};
    const bool ctrl_e[1] = {false};
    const WORD alt[1] = {VK_LMENU};
    const bool alt_e[1] = {false};
    const WORD win[1] = {VK_LWIN};
    const bool win_e[1] = {true};
    const WORD win_ctrl[2] = {VK_LWIN, VK_LCONTROL};
    const bool win_ctrl_e[2] = {true, false};

    switch (kind) {
        case MD_MACRO_APPROVE_ENTER:
        case MD_MACRO_ENTER:           return send_key_chord(nullptr, nullptr, 0u, VK_RETURN, false);
        case MD_MACRO_INTERRUPT_ESC:   return send_key_chord(nullptr, nullptr, 0u, VK_ESCAPE, false);
        case MD_MACRO_STOP_CTRL_C:     return send_key_chord(ctrl, ctrl_e, 1u, 'C', false);
        case MD_MACRO_SPACE_LEFT:      return send_key_chord(win_ctrl, win_ctrl_e, 2u, VK_LEFT, true);
        case MD_MACRO_SPACE_RIGHT:     return send_key_chord(win_ctrl, win_ctrl_e, 2u, VK_RIGHT, true);
        case MD_MACRO_MISSION_CONTROL: return send_key_chord(win, win_e, 1u, VK_TAB, false);
        case MD_MACRO_APP_SWITCH:      return send_key_chord(alt, alt_e, 1u, VK_TAB, false);
        case MD_MACRO_SPOTLIGHT:       return send_key_chord(nullptr, nullptr, 0u, VK_LWIN, true);
        case MD_MACRO_COPY:            return send_key_chord(ctrl, ctrl_e, 1u, 'C', false);
        case MD_MACRO_PASTE:           return send_key_chord(ctrl, ctrl_e, 1u, 'V', false);
        case MD_MACRO_UNDO:            return send_key_chord(ctrl, ctrl_e, 1u, 'Z', false);
        case MD_MACRO_CMD_K:           return send_key_chord(ctrl, ctrl_e, 1u, 'K', false);
        case MD_MACRO_ZOOM_CARET:      return send_key_chord(ctrl, ctrl_e, 1u, VK_OEM_PLUS, false);
        default:                       return MD_ERR_UNSUPPORTED;
    }
}

void md_win_release_held_inputs(void) {
    ensure_win_init();
    EnterCriticalSection(&g_input_lock);

    if (g_held_buttons_mask != 0u) {
        if ((g_held_buttons_mask & button_to_mask(MD_BTN_LEFT)) != 0u) {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_LEFTUP;
            (void)SendInput(1u, &in, sizeof(INPUT));
        }
        if ((g_held_buttons_mask & button_to_mask(MD_BTN_RIGHT)) != 0u) {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_RIGHTUP;
            (void)SendInput(1u, &in, sizeof(INPUT));
        }
        if ((g_held_buttons_mask & button_to_mask(MD_BTN_MIDDLE)) != 0u) {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_MIDDLEUP;
            (void)SendInput(1u, &in, sizeof(INPUT));
        }
        g_held_buttons_mask = 0u;
    }

    for (WORD vk : g_held_vks) {
        bool ext = (vk == VK_LWIN || vk == VK_RWIN || vk == VK_RCONTROL || vk == VK_RMENU ||
                    vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
                    vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT ||
                    vk == VK_DELETE);
        send_vk_event(vk, ext, false);
    }
    g_held_vks.clear();
    g_cursor_valid = false;

    LeaveCriticalSection(&g_input_lock);
}

MdStatus md_win_list_windows(MdWindowList *out_list) {
    if (!out_list) {
        return MD_ERR_INVALID_ARG;
    }
    ensure_win_init();
    std::memset(out_list, 0, sizeof(*out_list));

    RECT pr = primary_monitor_rect();
    out_list->display_width = (uint16_t)std::min<LONG>(65535, std::max<LONG>(1, pr.right - pr.left));
    out_list->display_height = (uint16_t)std::min<LONG>(65535, std::max<LONG>(1, pr.bottom - pr.top));

    EnumWindowsCtx ctx{};
    ctx.fg_hwnd = GetForegroundWindow();
    ctx.active_wid = 0u;
    (void)EnumWindows(enum_windows_cb, reinterpret_cast<LPARAM>(&ctx));

    out_list->active_window_id = ctx.active_wid;
    size_t idx = 0u;
    for (size_t i = 0u; i < ctx.coding.size() && idx < MD_MAX_WINDOWS; ++i) {
        out_list->items[idx++] = ctx.coding[i];
    }
    for (size_t i = 0u; i < ctx.other.size() && idx < MD_MAX_WINDOWS; ++i) {
        out_list->items[idx++] = ctx.other[i];
    }
    out_list->count = (uint16_t)idx;
    return MD_OK;
}

MdStatus md_win_focus_window(uint32_t window_id) {
    if (window_id == 0u) {
        return MD_ERR_INVALID_ARG;
    }
    ensure_win_init();

    HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(window_id));
    if (!IsWindow(hwnd)) {
        return MD_ERR_INVALID_ARG;
    }

    if (IsIconic(hwnd) != FALSE) {
        (void)ShowWindow(hwnd, SW_RESTORE);
    }
    (void)AllowSetForegroundWindow(ASFW_ANY);

    HWND fg = GetForegroundWindow();
    DWORD fg_tid = (fg != nullptr) ? GetWindowThreadProcessId(fg, nullptr) : 0u;
    DWORD cur_tid = GetCurrentThreadId();
    bool attached = false;
    if (fg_tid != 0u && fg_tid != cur_tid) {
        attached = (AttachThreadInput(cur_tid, fg_tid, TRUE) != FALSE);
    }

    (void)BringWindowToTop(hwnd);
    (void)SetForegroundWindow(hwnd);

    if (attached) {
        (void)AttachThreadInput(cur_tid, fg_tid, FALSE);
    }
    return MD_OK;
}

MdStatus md_win_set_clipboard_text(const char *utf8_text, size_t len) {
    if (!utf8_text) {
        return MD_ERR_INVALID_ARG;
    }
    ensure_win_init();

    std::wstring wstr = (len > 0u) ? utf8_to_wide(utf8_text, len) : std::wstring();
    EnterCriticalSection(&g_clip_lock);
    MdStatus st = MD_ERR_IO;
    if (open_clipboard_retry()) {
        if (write_unicode_clipboard_locked(wstr, false)) {
            st = MD_OK;
        }
        CloseClipboard();
        g_last_clip_seq = (int64_t)GetClipboardSequenceNumber();
    }
    LeaveCriticalSection(&g_clip_lock);
    return st;
}

MdStatus md_win_get_clipboard_text(char *out_buf, size_t cap, size_t *out_len) {
    if (!out_buf || cap == 0u || !out_len) {
        return MD_ERR_INVALID_ARG;
    }
    ensure_win_init();
    *out_len = 0u;
    out_buf[0] = '\0';

    EnterCriticalSection(&g_clip_lock);
    MdStatus st = MD_OK;
    if (open_clipboard_retry()) {
        if (IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE) {
            HANDLE h = GetClipboardData(CF_UNICODETEXT);
            if (h != nullptr) {
                const wchar_t *wptr = reinterpret_cast<const wchar_t *>(GlobalLock(h));
                if (wptr != nullptr) {
                    std::string utf8 = wide_to_utf8(wptr);
                    GlobalUnlock(h);
                    size_t copy_len = std::min(utf8.size(), cap - 1u);
                    if (copy_len > 0u) std::memcpy(out_buf, utf8.data(), copy_len);
                    out_buf[copy_len] = '\0';
                    *out_len = copy_len;
                    if (utf8.size() >= cap) {
                        st = MD_ERR_BUFFER_TOO_SMALL;
                    }
                }
            }
        }
        CloseClipboard();
    } else {
        st = MD_ERR_IO;
    }
    LeaveCriticalSection(&g_clip_lock);
    return st;
}

MdStatus md_win_clipboard_peek_if_changed(size_t max_bytes,
                                          int64_t *out_gen,
                                          char **out_utf8,
                                          size_t *out_len) {
    if (!out_gen || !out_utf8 || !out_len || max_bytes == 0u) {
        return MD_ERR_INVALID_ARG;
    }
    ensure_win_init();
    *out_gen = 0;
    *out_utf8 = nullptr;
    *out_len = 0u;

    EnterCriticalSection(&g_clip_lock);
    int64_t cur_seq = (int64_t)GetClipboardSequenceNumber();
    if (g_last_clip_seq < 0) {
        g_last_clip_seq = cur_seq;
        LeaveCriticalSection(&g_clip_lock);
        return MD_OK;
    }
    if (cur_seq == g_last_clip_seq) {
        LeaveCriticalSection(&g_clip_lock);
        return MD_OK;
    }

    MdStatus st = MD_OK;
    if (open_clipboard_retry()) {
        if (clipboard_is_excluded_locked() || IsClipboardFormatAvailable(CF_UNICODETEXT) == FALSE) {
            g_last_clip_seq = cur_seq;
        } else {
            HANDLE h = GetClipboardData(CF_UNICODETEXT);
            if (h != nullptr) {
                const wchar_t *wptr = reinterpret_cast<const wchar_t *>(GlobalLock(h));
                if (wptr != nullptr) {
                    std::string utf8 = wide_to_utf8(wptr);
                    GlobalUnlock(h);
                    if (utf8.empty()) {
                        g_last_clip_seq = cur_seq;
                    } else if (utf8.size() > max_bytes) {
                        st = MD_ERR_BUFFER_TOO_SMALL;
                    } else {
                        char *buf = reinterpret_cast<char *>(std::malloc(utf8.size() + 1u));
                        if (!buf) {
                            st = MD_ERR_NOMEM;
                        } else {
                            std::memcpy(buf, utf8.data(), utf8.size());
                            buf[utf8.size()] = '\0';
                            *out_gen = cur_seq;
                            *out_utf8 = buf;
                            *out_len = utf8.size();
                        }
                    }
                }
            } else {
                g_last_clip_seq = cur_seq;
            }
        }
        CloseClipboard();
    }
    LeaveCriticalSection(&g_clip_lock);
    return st;
}

void md_win_clipboard_ack_gen(int64_t gen) {
    ensure_win_init();
    EnterCriticalSection(&g_clip_lock);
    if (g_last_clip_seq < 0 || gen > g_last_clip_seq) {
        g_last_clip_seq = gen;
    }
    LeaveCriticalSection(&g_clip_lock);
}

MdStatus md_win_set_clipboard_image(const uint8_t *img_bytes, size_t len) {
    if (!img_bytes || len < 8u || len > MAX_CLIPBOARD_IMAGE_BYTES) {
        return MD_ERR_INVALID_ARG;
    }
    ensure_win_init();

    bool is_png = (img_bytes[0] == 0x89u && img_bytes[1] == 0x50u &&
                   img_bytes[2] == 0x4Eu && img_bytes[3] == 0x47u);

    HGLOBAL dib_mem = nullptr;
    (void)decode_image_to_dib_hglobal(img_bytes, len, &dib_mem);

    HGLOBAL png_mem = nullptr;
    if (is_png) {
        png_mem = GlobalAlloc(GMEM_MOVEABLE, len);
        if (png_mem != nullptr) {
            void *p = GlobalLock(png_mem);
            if (p != nullptr) {
                std::memcpy(p, img_bytes, len);
                GlobalUnlock(png_mem);
            } else {
                GlobalFree(png_mem);
                png_mem = nullptr;
            }
        }
    }

    if (dib_mem == nullptr && png_mem == nullptr) {
        return MD_ERR_INVALID_ARG;
    }

    EnterCriticalSection(&g_clip_lock);
    bool wrote = false;
    if (open_clipboard_retry()) {
        if (EmptyClipboard() != FALSE) {
            if (dib_mem != nullptr) {
                if (SetClipboardData(CF_DIB, dib_mem) != nullptr) {
                    dib_mem = nullptr;
                    wrote = true;
                }
            }
            if (png_mem != nullptr) {
                UINT fmt_png = RegisterClipboardFormatA("PNG");
                if (fmt_png != 0u && SetClipboardData(fmt_png, png_mem) != nullptr) {
                    png_mem = nullptr;
                    wrote = true;
                }
            }
        }
        CloseClipboard();
        g_last_clip_seq = (int64_t)GetClipboardSequenceNumber();
    }
    LeaveCriticalSection(&g_clip_lock);

    if (dib_mem != nullptr) GlobalFree(dib_mem);
    if (png_mem != nullptr) GlobalFree(png_mem);
    return wrote ? MD_OK : MD_ERR_IO;
}

MdStatus md_win_set_clipboard_image_and_paste(const uint8_t *img_bytes, size_t len) {
    MdStatus st = md_win_set_clipboard_image(img_bytes, len);
    if (st != MD_OK) {
        return st;
    }
    return md_win_inject_macro(MD_MACRO_PASTE);
}

MdStatus md_win_paste_text_preserve_clipboard(const char *utf8_text, size_t len) {
    if (!utf8_text || len == 0u) {
        return MD_ERR_INVALID_ARG;
    }
    ensure_win_init();

    std::wstring new_wstr = utf8_to_wide(utf8_text, len);
    EnterCriticalSection(&g_clip_lock);

    bool had_prev = false;
    std::wstring prev_wstr;
    MdStatus st = MD_ERR_IO;

    if (open_clipboard_retry()) {
        if (IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE) {
            HANDLE h = GetClipboardData(CF_UNICODETEXT);
            if (h != nullptr) {
                const wchar_t *wp = reinterpret_cast<const wchar_t *>(GlobalLock(h));
                if (wp != nullptr) {
                    prev_wstr = wp;
                    had_prev = true;
                    GlobalUnlock(h);
                }
            }
        }
        if (write_unicode_clipboard_locked(new_wstr, true)) {
            st = MD_OK;
        }
        CloseClipboard();
        g_last_clip_seq = (int64_t)GetClipboardSequenceNumber();
    }

    if (st == MD_OK) {
        st = md_win_inject_macro(MD_MACRO_PASTE);
        Sleep(80u);
        if (open_clipboard_retry()) {
            if (had_prev) {
                (void)write_unicode_clipboard_locked(prev_wstr, false);
            } else {
                (void)EmptyClipboard();
            }
            CloseClipboard();
            g_last_clip_seq = (int64_t)GetClipboardSequenceNumber();
        }
    }

    LeaveCriticalSection(&g_clip_lock);
    return st;
}

/* =========================================================================
 * Unified Dormant Host Actions Required By relay_lib (include/types.h)
 * ========================================================================= */

RelayStatus host_clipboard_set_text(const char *utf8, size_t len, bool paste) {
    if (!utf8) {
        return STATUS_ERR_INVALID;
    }
    MdStatus st = md_win_set_clipboard_text(utf8, len);
    if (st != MD_OK) {
        return STATUS_ERR_IO;
    }
    if (paste) {
        (void)md_win_inject_macro(MD_MACRO_PASTE);
    }
    return STATUS_OK;
}

RelayStatus host_clipboard_set_image(const uint8_t *bytes, size_t len, bool paste) {
    if (!bytes || len < 8u || len > MAX_CLIPBOARD_IMAGE_BYTES) {
        return STATUS_ERR_INVALID;
    }
    MdStatus st = paste ? md_win_set_clipboard_image_and_paste(bytes, len)
                        : md_win_set_clipboard_image(bytes, len);
    return (st == MD_OK) ? STATUS_OK : STATUS_ERR_IO;
}

RelayStatus host_paste_text_preserve_clipboard(const char *utf8, size_t len) {
    MdStatus st = md_win_paste_text_preserve_clipboard(utf8, len);
    return (st == MD_OK) ? STATUS_OK : STATUS_ERR_IO;
}

bool host_freefall_available(void) {
    return false;
}

void host_freefall_status(char *out_provider,
                          size_t prov_cap,
                          bool *out_running,
                          char *out_state,
                          size_t st_cap,
                          char *out_detail,
                          size_t det_cap) {
    if (out_provider && prov_cap > 0u) (void)std::snprintf(out_provider, prov_cap, "chatgpt:");
    if (out_running) *out_running = false;
    if (out_state && st_cap > 0u) (void)std::snprintf(out_state, st_cap, "unavailable");
    if (out_detail && det_cap > 0u) out_detail[0] = '\0';
}

RelayStatus host_freefall_run_task(const char *utf8, size_t len) {
    (void)utf8;
    (void)len;
    return STATUS_ERR_UNSUPPORTED;
}

RelayStatus host_freefall_stop(void) {
    return STATUS_ERR_UNSUPPORTED;
}

RelayStatus host_freefall_set_provider(const char *provider, size_t len) {
    (void)provider;
    (void)len;
    return STATUS_ERR_UNSUPPORTED;
}

int host_run_menubar_app(Hub *hub, ScreenHost *sh) {
    (void)hub;
    (void)sh;
    return 1;
}

} /* extern "C" */
