/*
 * fastcontrol: Native Windows GUI Observation And Automation Backend
 *
 * Implements the fc_gui_platform_* contract (include/screen/fc_gui.h):
 * - Per-Monitor V2 display and window enumeration with DWM extended bounds and DPI scale
 * - Fast 1-shot PrintWindow (PW_RENDERFULLCONTENT) and GDI BitBlt (SRCCOPY | CAPTUREBLT)
 *   capture returning top-down 32bpp BGRA with zero UDP stream startup and 0.0% idle cost
 * - Native WIC PNG and 24bpp BGR JPEG encoding using only inbox Windows DLLs
 * - Dedicated lazy-started MTA IUIAutomation2 worker thread with CacheRequest batching,
 *   dormant Chromium/Edge/Electron WM_GETOBJECT activation, mandatory fail-closed
 *   IsPassword redaction, modal detection, RuntimeId validation, and native UIA patterns
 * - Multi-monitor negative-coordinate-safe virtual desktop physical pixel input injection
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
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <winsock2.h>
#include <windows.h>
#include <dwmapi.h>
#include <objbase.h>
#include <oleauto.h>
#include <ocidl.h>
#include <wincodec.h>
#include <uiautomation.h>
#include <roapi.h>
#include <winstring.h>
#include <robuffer.h>
#include <asyncinfo.h>
#include <windows.foundation.h>
#include <windows.foundation.collections.h>
#include <windows.globalization.h>
#include <windows.storage.streams.h>
#include <windows.graphics.imaging.h>
#include <windows.media.ocr.h>
#include <process.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <new>
#include <string>
#include <unordered_set>
#include <vector>

#include "screen/fc_gui.h"
#include "md_win_internal.h"

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002u
#endif
#ifndef CAPTUREBLT
#define CAPTUREBLT 0x40000000u
#endif
#ifndef DWMWA_EXTENDED_FRAME_BOUNDS
#define DWMWA_EXTENDED_FRAME_BOUNDS 9
#endif
#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif
#ifndef OBJID_CLIENT
#define OBJID_CLIENT ((LONG)0xFFFFFFFC)
#endif

namespace {

static constexpr int kMdtEffectiveDpi = 0;
static constexpr DWORD kUiaConnTimeoutMs = 500u;
static constexpr DWORD kUiaTxnTimeoutMs = 1000u;
static constexpr DWORD kUiaIdleExitMs = 60000u;
static constexpr DWORD kUiaShutdownWaitMs = 3000u;

typedef HRESULT (WINAPI *PFN_GetDpiForMonitor)(HMONITOR, int, UINT *, UINT *);
typedef UINT (WINAPI *PFN_GetDpiForWindow)(HWND);
typedef HRESULT (WINAPI *PFN_RoGetActivationFactory)(HSTRING, REFIID, void **);
typedef HRESULT (WINAPI *PFN_WindowsCreateStringReference)(PCWSTR, UINT32, HSTRING_HEADER *, HSTRING *);
typedef HRESULT (WINAPI *PFN_WindowsDeleteString)(HSTRING);
typedef PCWSTR  (WINAPI *PFN_WindowsGetStringRawBuffer)(HSTRING, UINT32 *);

static INIT_ONCE g_gui_init_once = INIT_ONCE_STATIC_INIT;
static volatile LONG g_gui_initialized = 0;
static PFN_GetDpiForMonitor g_get_dpi_for_monitor = nullptr;
static PFN_GetDpiForWindow g_get_dpi_for_window = nullptr;
static PFN_RoGetActivationFactory g_ro_get_activation_factory = nullptr;
static PFN_WindowsCreateStringReference g_win_create_str_ref = nullptr;
static PFN_WindowsDeleteString g_win_delete_str = nullptr;
static PFN_WindowsGetStringRawBuffer g_win_get_str_buf = nullptr;

static CRITICAL_SECTION g_gui_input_cs;
static uint8_t g_gui_held_mods = 0u;
static uint8_t g_gui_held_buttons = 0u;

struct UiaJob {
    std::function<FcGuiStatus(IUIAutomation *, IUIAutomationTreeWalker *)> fn;
    FcGuiStatus result = FC_GUI_ERR_IO;
    bool done = false;
    CONDITION_VARIABLE done_cv;
};

static CRITICAL_SECTION g_uia_cs;
static CONDITION_VARIABLE g_uia_cv;
static HANDLE g_uia_thread = nullptr;
static bool g_uia_running = false;
static bool g_uia_shutting_down = false;
static std::deque<UiaJob *> g_uia_queue;
static std::unordered_set<uintptr_t> g_activated_web_hwnds;

struct WinUiaRef {
    HWND hwnd = nullptr;
    DWORD pid = 0u;
    std::vector<int> runtime_id;
};

template <typename T>
static void safe_release(T *&ptr) {
    if (ptr != nullptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

static BOOL CALLBACK gui_init_once_cb(PINIT_ONCE /*once*/, PVOID /*param*/, PVOID * /*ctx*/) {
    md_win_input_init();
    InitializeCriticalSection(&g_gui_input_cs);
    InitializeCriticalSection(&g_uia_cs);
    InitializeConditionVariable(&g_uia_cv);

    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (shcore != nullptr) {
        g_get_dpi_for_monitor = reinterpret_cast<PFN_GetDpiForMonitor>(
            reinterpret_cast<void *>(GetProcAddress(shcore, "GetDpiForMonitor")));
    }
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32 != nullptr) {
        g_get_dpi_for_window = reinterpret_cast<PFN_GetDpiForWindow>(
            reinterpret_cast<void *>(GetProcAddress(u32, "GetDpiForWindow")));
    }

    HMODULE m_winrt = LoadLibraryW(L"api-ms-win-core-winrt-l1-1-0.dll");
    HMODULE m_winrt_str = LoadLibraryW(L"api-ms-win-core-winrt-string-l1-1-0.dll");
    if (m_winrt != nullptr && m_winrt_str != nullptr) {
        g_ro_get_activation_factory = reinterpret_cast<PFN_RoGetActivationFactory>(
            reinterpret_cast<void *>(GetProcAddress(m_winrt, "RoGetActivationFactory")));
        g_win_create_str_ref = reinterpret_cast<PFN_WindowsCreateStringReference>(
            reinterpret_cast<void *>(GetProcAddress(m_winrt_str, "WindowsCreateStringReference")));
        g_win_delete_str = reinterpret_cast<PFN_WindowsDeleteString>(
            reinterpret_cast<void *>(GetProcAddress(m_winrt_str, "WindowsDeleteString")));
        g_win_get_str_buf = reinterpret_cast<PFN_WindowsGetStringRawBuffer>(
            reinterpret_cast<void *>(GetProcAddress(m_winrt_str, "WindowsGetStringRawBuffer")));
    }

    InterlockedExchange(&g_gui_initialized, 1);
    return TRUE;
}

static void ensure_gui_init(void) {
    (void)InitOnceExecuteOnce(&g_gui_init_once, gui_init_once_cb, nullptr, nullptr);
}

static inline uint32_t hwnd_to_u32(HWND hwnd) {
    return (uint32_t)(uintptr_t)hwnd;
}

static inline HWND u32_to_hwnd(uint32_t wid) {
    return reinterpret_cast<HWND>(static_cast<uintptr_t>(wid));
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
        bool match = true;
        for (size_t j = 0u; j < nl; ++j) {
            if (std::tolower((unsigned char)hay[i + j]) != std::tolower((unsigned char)needle[j])) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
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

static std::string bstr_take_utf8(BSTR &bstr, UINT max_wchars = 1024u) {
    if (bstr == nullptr) return std::string();
    UINT blen = SysStringLen(bstr);
    UINT take = (blen > max_wchars) ? max_wchars : blen;
    std::string out = (take > 0u) ? wide_to_utf8(bstr, (int)take) : std::string();
    SysFreeString(bstr);
    bstr = nullptr;
    return out;
}

static FcGuiStatus md_to_gui_status(MdStatus st) {
    switch (st) {
        case MD_OK:                  return FC_GUI_OK;
        case MD_ERR_INVALID_ARG:     return FC_GUI_ERR_INVALID;
        case MD_ERR_NOMEM:           return FC_GUI_ERR_NOMEM;
        case MD_ERR_TIMEOUT:         return FC_GUI_ERR_TIMEOUT;
        case MD_ERR_UNSUPPORTED:     return FC_GUI_ERR_UNSUPPORTED;
        case MD_ERR_PERMISSION:      return FC_GUI_ERR_PERM_AX;
        case MD_ERR_BUSY:            return FC_GUI_ERR_BUSY;
        default:                     return FC_GUI_ERR_IO;
    }
}

static std::string strip_mnemonic_amp(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0u; i < in.size(); ++i) {
        if (in[i] == '&') {
            if (i + 1u < in.size() && in[i + 1u] == '&') {
                out.push_back('&');
                ++i;
            }
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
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

static bool is_chromium_or_electron_app(const char *name) {
    static const char *const kWebApps[] = {
        "chrome", "msedge", "brave", "arc", "opera", "vivaldi",
        "Code", "Cursor", "Antigravity", "electron", "slack",
        "discord", "notion", "claude", "msedgewebview2", "teams", "ms-teams"
    };
    for (size_t i = 0u; i < sizeof(kWebApps) / sizeof(kWebApps[0]); ++i) {
        if (equals_ci(name, kWebApps[i])) return true;
    }
    return contains_ci(name, "electron") || contains_ci(name, "webview");
}

static bool is_sensitive_password_app(const char *name) {
    static const char *const kPwApps[] = {
        "CredentialUIBroker", "1Password", "Bitwarden", "KeePass",
        "KeePassXC", "LastPass", "Dashlane", "RoboForm", "Enpass"
    };
    for (size_t i = 0u; i < sizeof(kPwApps) / sizeof(kPwApps[0]); ++i) {
        if (equals_ci(name, kPwApps[i])) return true;
    }
    return contains_ci(name, "CredentialUI") || contains_ci(name, "1Password") ||
           contains_ci(name, "Bitwarden") || contains_ci(name, "KeePass");
}

static bool is_excluded_shell_owner(const char *name) {
    static const char *const kExcl[] = {
        "TextInputHost", "SearchHost", "ShellExperienceHost",
        "StartMenuExperienceHost", "LockApp"
    };
    for (size_t i = 0u; i < sizeof(kExcl) / sizeof(kExcl[0]); ++i) {
        if (equals_ci(name, kExcl[i])) return true;
    }
    return false;
}

static void query_process_names(DWORD pid, std::string &out_app, std::string &out_exe) {
    out_app.clear();
    out_exe.clear();
    if (pid == 0u) return;

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr) return;

    wchar_t path[MAX_PATH * 2];
    DWORD sz = (DWORD)(sizeof(path) / sizeof(path[0]));
    if (QueryFullProcessImageNameW(proc, 0u, path, &sz) != FALSE && sz > 0u) {
        const wchar_t *base = path;
        for (DWORD i = 0u; i < sz; ++i) {
            if (path[i] == L'\\' || path[i] == L'/') {
                base = path + i + 1u;
            }
        }
        out_exe = wide_to_utf8(base);
        out_app = out_exe;
        if (out_app.size() > 4u) {
            const char *tail = out_app.c_str() + (out_app.size() - 4u);
            if (equals_ci(tail, ".exe")) {
                out_app.resize(out_app.size() - 4u);
            }
        }
    }
    CloseHandle(proc);
}

static std::string get_window_title_utf8(HWND hwnd) {
    if (hwnd == nullptr || !IsWindow(hwnd)) return std::string();
    int tlen = GetWindowTextLengthW(hwnd);
    if (tlen <= 0) return std::string();
    std::wstring buf((size_t)tlen + 1u, L'\0');
    int copied = GetWindowTextW(hwnd, buf.data(), tlen + 1);
    if (copied <= 0) return std::string();
    buf.resize((size_t)copied);
    return wide_to_utf8(buf.c_str(), (int)buf.size());
}

static std::string get_window_class_utf8(HWND hwnd) {
    if (hwnd == nullptr || !IsWindow(hwnd)) return std::string();
    wchar_t cls[128]{};
    int n = GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    if (n <= 0) return std::string();
    return wide_to_utf8(cls, n);
}

static bool get_hwnd_extended_rect(HWND hwnd, RECT *out_rect) {
    if (!hwnd || !out_rect || !IsWindow(hwnd)) return false;
    RECT r{};
    HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r));
    if (FAILED(hr) || (r.right - r.left) <= 0 || (r.bottom - r.top) <= 0) {
        if (GetWindowRect(hwnd, &r) == FALSE) {
            return false;
        }
    }
    *out_rect = r;
    return true;
}

static bool is_hwnd_cloaked(HWND hwnd) {
    DWORD cloaked = 0u;
    HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    return SUCCEEDED(hr) && cloaked != 0u;
}

static UINT query_monitor_dpi(HMONITOR hmon) {
    if (hmon != nullptr && g_get_dpi_for_monitor != nullptr) {
        UINT dx = 96u, dy = 96u;
        if (SUCCEEDED(g_get_dpi_for_monitor(hmon, kMdtEffectiveDpi, &dx, &dy)) && dx > 0u) {
            return dx;
        }
    }
    return 96u;
}

static UINT query_window_dpi(HWND hwnd, UINT fallback_dpi) {
    if (hwnd != nullptr && g_get_dpi_for_window != nullptr) {
        UINT dpi = g_get_dpi_for_window(hwnd);
        if (dpi > 0u) {
            return dpi;
        }
    }
    return fallback_dpi;
}

static double query_monitor_dpi_scale(HMONITOR hmon) {
    return (double)query_monitor_dpi(hmon) / 96.0;
}

/* =========================================================================
 * Display Enumeration Helpers
 * ========================================================================= */

struct WinDisplayEntry {
    HMONITOR hmon = nullptr;
    RECT rc_monitor{};
    std::string device_key;
    FcGuiDisplayInfo info{};
};

static BOOL CALLBACK enum_displays_cb(HMONITOR hmon,
                                      HDC /*hdc*/,
                                      LPRECT /*lprc*/,
                                      LPARAM lparam) {
    auto *entries = reinterpret_cast<std::vector<WinDisplayEntry> *>(lparam);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hmon, &mi) == FALSE) {
        return TRUE;
    }

    WinDisplayEntry e{};
    e.hmon = hmon;
    e.rc_monitor = mi.rcMonitor;

    std::string dev = wide_to_utf8(mi.szDevice);
    e.device_key = dev;

    /* Friendly display label: prefer non-generic monitor string, fallback to DISPLAYx. */
    std::string short_dev = dev;
    if (short_dev.rfind("\\\\.\\", 0u) == 0u) {
        short_dev = short_dev.substr(4u);
    }
    std::string label = short_dev;
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    if (EnumDisplayDevicesW(mi.szDevice, 0u, &dd, 0u) != FALSE) {
        std::string friendly = wide_to_utf8(dd.DeviceString);
        if (!friendly.empty() && !equals_ci(friendly.c_str(), "Generic PnP Monitor") &&
            !equals_ci(friendly.c_str(), "Generic Non-PnP Monitor")) {
            label = friendly;
        }
    }
    if (label.empty()) {
        label = "Display";
    }

    LONG mw = std::max<LONG>(1, mi.rcMonitor.right - mi.rcMonitor.left);
    LONG mh = std::max<LONG>(1, mi.rcMonitor.bottom - mi.rcMonitor.top);
    LONG ww = std::max<LONG>(0, mi.rcWork.right - mi.rcWork.left);
    LONG wh = std::max<LONG>(0, mi.rcWork.bottom - mi.rcWork.top);

    copy_cstr(e.info.name, sizeof(e.info.name), label.c_str());
    e.info.bounds.x = (double)mi.rcMonitor.left;
    e.info.bounds.y = (double)mi.rcMonitor.top;
    e.info.bounds.w = (double)mw;
    e.info.bounds.h = (double)mh;
    e.info.work_area.x = (double)mi.rcWork.left;
    e.info.work_area.y = (double)mi.rcWork.top;
    e.info.work_area.w = (double)ww;
    e.info.work_area.h = (double)wh;
    e.info.backing_w = (uint32_t)mw;
    e.info.backing_h = (uint32_t)mh;
    e.info.dpi_scale = query_monitor_dpi_scale(hmon);
    e.info.is_primary = ((mi.dwFlags & MONITORINFOF_PRIMARY) != 0u);

    entries->push_back(e);
    return TRUE;
}

static void enumerate_displays_internal(std::vector<WinDisplayEntry> &out) {
    out.clear();
    (void)EnumDisplayMonitors(nullptr, nullptr, enum_displays_cb, reinterpret_cast<LPARAM>(&out));

    std::sort(out.begin(), out.end(), [](const WinDisplayEntry &a, const WinDisplayEntry &b) {
        if (a.info.is_primary != b.info.is_primary) return a.info.is_primary;
        if (a.rc_monitor.left != b.rc_monitor.left) return a.rc_monitor.left < b.rc_monitor.left;
        if (a.rc_monitor.top != b.rc_monitor.top) return a.rc_monitor.top < b.rc_monitor.top;
        return a.device_key < b.device_key;
    });

    for (size_t i = 0u; i < out.size(); ++i) {
        out[i].info.display_id = (uint32_t)(i + 1u);
    }
}

static uint32_t lookup_display_id(const std::vector<WinDisplayEntry> &displays, HMONITOR hmon) {
    for (const auto &d : displays) {
        if (d.hmon == hmon) return d.info.display_id;
    }
    return displays.empty() ? 0u : displays[0].info.display_id;
}

static RECT get_virtual_desktop_rect(void) {
    RECT r{};
    r.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    r.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    LONG vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    LONG vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) {
        r.left = 0;
        r.top = 0;
        r.right = std::max<LONG>(1, GetSystemMetrics(SM_CXSCREEN));
        r.bottom = std::max<LONG>(1, GetSystemMetrics(SM_CYSCREEN));
        return r;
    }
    r.right = r.left + vw;
    r.bottom = r.top + vh;
    return r;
}

/* =========================================================================
 * Dedicated Lazy MTA IUIAutomation2 Worker Thread
 * ========================================================================= */

static unsigned __stdcall uia_worker_proc(void * /*arg*/) {
    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool com_init = SUCCEEDED(com_hr);

    IUIAutomation *uia = nullptr;
    IUIAutomationTreeWalker *walker = nullptr;

    IUIAutomation2 *uia2 = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER,
                                  __uuidof(IUIAutomation2),
                                  reinterpret_cast<void **>(&uia2));
    if (SUCCEEDED(hr) && uia2 != nullptr) {
        (void)uia2->put_ConnectionTimeout(kUiaConnTimeoutMs);
        (void)uia2->put_TransactionTimeout(kUiaTxnTimeoutMs);
        uia = uia2;
    } else {
        safe_release(uia2);
        hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                              __uuidof(IUIAutomation),
                              reinterpret_cast<void **>(&uia));
    }

    if (SUCCEEDED(hr) && uia != nullptr) {
        (void)uia->get_ControlViewWalker(&walker);
    }

    for (;;) {
        UiaJob *job = nullptr;
        EnterCriticalSection(&g_uia_cs);
        while (g_uia_queue.empty() && !g_uia_shutting_down) {
            BOOL woke = SleepConditionVariableCS(&g_uia_cv, &g_uia_cs, kUiaIdleExitMs);
            if (woke == FALSE && GetLastError() == ERROR_TIMEOUT && g_uia_queue.empty()) {
                break;
            }
        }
        if (g_uia_queue.empty()) {
            g_uia_running = false;
            LeaveCriticalSection(&g_uia_cs);
            break;
        }
        job = g_uia_queue.front();
        g_uia_queue.pop_front();
        LeaveCriticalSection(&g_uia_cs);

        FcGuiStatus st = FC_GUI_ERR_IO;
        if (uia != nullptr && walker != nullptr) {
            st = job->fn(uia, walker);
        }

        EnterCriticalSection(&g_uia_cs);
        job->result = st;
        job->done = true;
        WakeConditionVariable(&job->done_cv);
        LeaveCriticalSection(&g_uia_cs);
    }

    safe_release(walker);
    safe_release(uia);
    if (com_init) {
        CoUninitialize();
    }
    return 0u;
}

static FcGuiStatus uia_run(std::function<FcGuiStatus(IUIAutomation *, IUIAutomationTreeWalker *)> fn) {
    ensure_gui_init();

    UiaJob job{};
    job.fn = std::move(fn);
    job.result = FC_GUI_ERR_IO;
    job.done = false;
    InitializeConditionVariable(&job.done_cv);

    EnterCriticalSection(&g_uia_cs);
    for (;;) {
        if (g_uia_shutting_down) {
            LeaveCriticalSection(&g_uia_cs);
            return FC_GUI_ERR_CANCELLED;
        }
        if (!g_uia_running) {
            if (g_uia_thread != nullptr) {
                HANDLE stale = g_uia_thread;
                g_uia_thread = nullptr;
                LeaveCriticalSection(&g_uia_cs);
                (void)WaitForSingleObject(stale, INFINITE);
                CloseHandle(stale);
                EnterCriticalSection(&g_uia_cs);
                continue;
            }
            uintptr_t th = _beginthreadex(nullptr, 0u, uia_worker_proc, nullptr, 0u, nullptr);
            if (th == 0u) {
                LeaveCriticalSection(&g_uia_cs);
                return FC_GUI_ERR_IO;
            }
            g_uia_thread = reinterpret_cast<HANDLE>(th);
            g_uia_running = true;
        }
        break;
    }

    g_uia_queue.push_back(&job);
    WakeConditionVariable(&g_uia_cv);

    while (!job.done) {
        (void)SleepConditionVariableCS(&job.done_cv, &g_uia_cs, INFINITE);
    }
    FcGuiStatus res = job.result;
    LeaveCriticalSection(&g_uia_cs);
    return res;
}

/* =========================================================================
 * UIA Helpers: CacheRequest, Properties, Redaction, And Ref Resolution
 * ========================================================================= */

static IUIAutomationCacheRequest *create_uia_cache_request(IUIAutomation *uia, bool include_children) {
    if (!uia) return nullptr;
    IUIAutomationCacheRequest *req = nullptr;
    if (FAILED(uia->CreateCacheRequest(&req)) || !req) {
        return nullptr;
    }

    /* Strictly NEVER cache UIA_ValueValuePropertyId so password fields are checked first. */
    static const PROPERTYID kProps[] = {
        UIA_ControlTypePropertyId,
        UIA_LocalizedControlTypePropertyId,
        UIA_NamePropertyId,
        UIA_AutomationIdPropertyId,
        UIA_BoundingRectanglePropertyId,
        UIA_IsEnabledPropertyId,
        UIA_HasKeyboardFocusPropertyId,
        UIA_IsOffscreenPropertyId,
        UIA_IsPasswordPropertyId,
        UIA_RuntimeIdPropertyId,
        UIA_IsInvokePatternAvailablePropertyId,
        UIA_IsValuePatternAvailablePropertyId,
        UIA_IsTogglePatternAvailablePropertyId,
        UIA_IsSelectionItemPatternAvailablePropertyId,
        UIA_IsExpandCollapsePatternAvailablePropertyId,
        UIA_IsScrollPatternAvailablePropertyId,
        UIA_IsWindowPatternAvailablePropertyId,
        UIA_ValueIsReadOnlyPropertyId,
        UIA_ToggleToggleStatePropertyId,
        UIA_SelectionItemIsSelectedPropertyId,
        UIA_ExpandCollapseExpandCollapseStatePropertyId,
        UIA_WindowIsModalPropertyId
    };
    for (size_t i = 0u; i < sizeof(kProps) / sizeof(kProps[0]); ++i) {
        (void)req->AddProperty(kProps[i]);
    }

    if (include_children) {
        (void)req->put_TreeScope(static_cast<TreeScope>(TreeScope_Element | TreeScope_Children));
        IUIAutomationCondition *ctrl_cond = nullptr;
        if (SUCCEEDED(uia->get_ControlViewCondition(&ctrl_cond)) && ctrl_cond != nullptr) {
            (void)req->put_TreeFilter(ctrl_cond);
            ctrl_cond->Release();
        }
    } else {
        (void)req->put_TreeScope(TreeScope_Element);
    }

    return req;
}

static bool get_cached_bool_prop(IUIAutomationElement *el, PROPERTYID pid, bool *out_val) {
    if (!el || !out_val) return false;
    VARIANT v;
    VariantInit(&v);
    bool ok = false;
    if (SUCCEEDED(el->GetCachedPropertyValue(pid, &v))) {
        if (v.vt == VT_BOOL) {
            *out_val = (v.boolVal != VARIANT_FALSE);
            ok = true;
        }
    }
    VariantClear(&v);
    return ok;
}

static bool get_cached_i4_prop(IUIAutomationElement *el, PROPERTYID pid, long *out_val) {
    if (!el || !out_val) return false;
    VARIANT v;
    VariantInit(&v);
    bool ok = false;
    if (SUCCEEDED(el->GetCachedPropertyValue(pid, &v))) {
        if (v.vt == VT_I4) {
            *out_val = v.lVal;
            ok = true;
        } else if (v.vt == VT_INT) {
            *out_val = v.intVal;
            ok = true;
        }
    }
    VariantClear(&v);
    return ok;
}

static bool extract_safearray_i4(SAFEARRAY *sa, std::vector<int> &out_rid) {
    out_rid.clear();
    if (sa == nullptr) return false;
    LONG lb = 0, ub = -1;
    if (FAILED(SafeArrayGetLBound(sa, 1u, &lb)) || FAILED(SafeArrayGetUBound(sa, 1u, &ub)) || ub < lb) {
        return false;
    }
    LONG count = ub - lb + 1;
    if (count <= 0 || count > 64) return false;
    void *data = nullptr;
    if (FAILED(SafeArrayAccessData(sa, &data)) || data == nullptr) {
        return false;
    }
    const int *ints = reinterpret_cast<const int *>(data);
    out_rid.assign(ints, ints + count);
    (void)SafeArrayUnaccessData(sa);
    return !out_rid.empty();
}

static bool extract_runtime_id(IUIAutomationElement *el, bool use_cached, std::vector<int> &out_rid) {
    out_rid.clear();
    if (!el) return false;
    if (use_cached) {
        VARIANT v;
        VariantInit(&v);
        if (SUCCEEDED(el->GetCachedPropertyValue(UIA_RuntimeIdPropertyId, &v))) {
            if (v.vt == (VT_ARRAY | VT_I4) && v.parray != nullptr) {
                (void)extract_safearray_i4(v.parray, out_rid);
            }
        }
        VariantClear(&v);
        if (!out_rid.empty()) return true;
    }
    SAFEARRAY *sa = nullptr;
    if (SUCCEEDED(el->GetRuntimeId(&sa)) && sa != nullptr) {
        (void)extract_safearray_i4(sa, out_rid);
        SafeArrayDestroy(sa);
    }
    return !out_rid.empty();
}

static const char *uia_control_type_name(CONTROLTYPEID ct) {
    switch (ct) {
        case UIA_ButtonControlTypeId:       return "Button";
        case UIA_CalendarControlTypeId:     return "Calendar";
        case UIA_CheckBoxControlTypeId:     return "CheckBox";
        case UIA_ComboBoxControlTypeId:     return "ComboBox";
        case UIA_EditControlTypeId:         return "Edit";
        case UIA_HyperlinkControlTypeId:    return "Hyperlink";
        case UIA_ImageControlTypeId:        return "Image";
        case UIA_ListItemControlTypeId:     return "ListItem";
        case UIA_ListControlTypeId:         return "List";
        case UIA_MenuControlTypeId:         return "Menu";
        case UIA_MenuBarControlTypeId:      return "MenuBar";
        case UIA_MenuItemControlTypeId:     return "MenuItem";
        case UIA_ProgressBarControlTypeId:  return "ProgressBar";
        case UIA_RadioButtonControlTypeId:  return "RadioButton";
        case UIA_ScrollBarControlTypeId:    return "ScrollBar";
        case UIA_SliderControlTypeId:       return "Slider";
        case UIA_SpinnerControlTypeId:      return "Spinner";
        case UIA_StatusBarControlTypeId:    return "StatusBar";
        case UIA_TabControlTypeId:          return "Tab";
        case UIA_TabItemControlTypeId:      return "TabItem";
        case UIA_TextControlTypeId:         return "Text";
        case UIA_ToolBarControlTypeId:      return "ToolBar";
        case UIA_ToolTipControlTypeId:      return "ToolTip";
        case UIA_TreeControlTypeId:         return "Tree";
        case UIA_TreeItemControlTypeId:     return "TreeItem";
        case UIA_CustomControlTypeId:       return "Custom";
        case UIA_GroupControlTypeId:        return "Group";
        case UIA_ThumbControlTypeId:        return "Thumb";
        case UIA_DataGridControlTypeId:     return "DataGrid";
        case UIA_DataItemControlTypeId:     return "DataItem";
        case UIA_DocumentControlTypeId:     return "Document";
        case UIA_SplitButtonControlTypeId:  return "SplitButton";
        case UIA_WindowControlTypeId:       return "Window";
        case UIA_PaneControlTypeId:         return "Pane";
        case UIA_HeaderControlTypeId:       return "Header";
        case UIA_HeaderItemControlTypeId:   return "HeaderItem";
        case UIA_TableControlTypeId:        return "Table";
        case UIA_TitleBarControlTypeId:     return "TitleBar";
        case UIA_SeparatorControlTypeId:    return "Separator";
        default:                            return "Unknown";
    }
}

static FcGuiRole map_uia_role(CONTROLTYPEID ct,
                              const char *localized,
                              const char *name,
                              const char *auto_id,
                              uint32_t actions,
                              bool is_modal,
                              bool is_password) {
    if (is_password) return FC_ROLE_PASSWORD;

    switch (ct) {
        case UIA_WindowControlTypeId:
            return is_modal ? FC_ROLE_DIALOG : FC_ROLE_WINDOW;
        case UIA_PaneControlTypeId:
            return FC_ROLE_PANE;
        case UIA_GroupControlTypeId:
            return FC_ROLE_GROUP;
        case UIA_ToolBarControlTypeId:
        case UIA_TitleBarControlTypeId:
            return FC_ROLE_TOOLBAR;
        case UIA_MenuBarControlTypeId:
            return FC_ROLE_MENUBAR;
        case UIA_MenuControlTypeId:
            return FC_ROLE_MENU;
        case UIA_MenuItemControlTypeId:
            return FC_ROLE_MENUITEM;
        case UIA_ButtonControlTypeId:
        case UIA_SplitButtonControlTypeId:
            return FC_ROLE_BUTTON;
        case UIA_HyperlinkControlTypeId:
            return FC_ROLE_LINK;
        case UIA_EditControlTypeId:
            if (contains_ci(localized, "search") || contains_ci(name, "search") ||
                contains_ci(auto_id, "search")) {
                return FC_ROLE_SEARCHFIELD;
            }
            if (contains_ci(localized, "multi") || contains_ci(localized, "textarea")) {
                return FC_ROLE_TEXTAREA;
            }
            return FC_ROLE_TEXTFIELD;
        case UIA_DocumentControlTypeId:
            return FC_ROLE_WEBAREA;
        case UIA_CheckBoxControlTypeId:
            if (contains_ci(localized, "switch") || contains_ci(localized, "toggle")) {
                return FC_ROLE_SWITCH;
            }
            return FC_ROLE_CHECKBOX;
        case UIA_RadioButtonControlTypeId:
            return FC_ROLE_RADIO;
        case UIA_ComboBoxControlTypeId:
            return FC_ROLE_COMBOBOX;
        case UIA_ListControlTypeId:
            return FC_ROLE_LISTBOX;
        case UIA_ListItemControlTypeId:
            return FC_ROLE_LISTITEM;
        case UIA_TabControlTypeId:
            return FC_ROLE_TABLIST;
        case UIA_TabItemControlTypeId:
            return FC_ROLE_TAB;
        case UIA_TableControlTypeId:
        case UIA_DataGridControlTypeId:
            return FC_ROLE_TABLE;
        case UIA_DataItemControlTypeId:
            return FC_ROLE_ROW;
        case UIA_HeaderControlTypeId:
            return FC_ROLE_HEADING;
        case UIA_HeaderItemControlTypeId:
            return FC_ROLE_CELL;
        case UIA_TreeControlTypeId:
            return FC_ROLE_TREE;
        case UIA_TreeItemControlTypeId:
            return FC_ROLE_TREEITEM;
        case UIA_SliderControlTypeId:
        case UIA_SpinnerControlTypeId:
            return FC_ROLE_SLIDER;
        case UIA_ScrollBarControlTypeId:
            return FC_ROLE_SCROLLBAR;
        case UIA_ProgressBarControlTypeId:
            return FC_ROLE_PROGRESSBAR;
        case UIA_ImageControlTypeId:
            return FC_ROLE_IMAGE;
        case UIA_TextControlTypeId:
        case UIA_StatusBarControlTypeId:
        case UIA_ToolTipControlTypeId:
            if (contains_ci(localized, "heading")) return FC_ROLE_HEADING;
            return FC_ROLE_TEXT;
        case UIA_CustomControlTypeId:
            if ((actions & FC_ACT_TOGGLE) != 0u) return FC_ROLE_SWITCH;
            if ((actions & FC_ACT_PRESS) != 0u) return FC_ROLE_BUTTON;
            if ((actions & FC_ACT_SET_VALUE) != 0u) return FC_ROLE_TEXTFIELD;
            if (contains_ci(localized, "heading")) return FC_ROLE_HEADING;
            if (contains_ci(localized, "alert")) return FC_ROLE_ALERT;
            if (contains_ci(localized, "dialog")) return FC_ROLE_DIALOG;
            return FC_ROLE_GROUP;
        default:
            return FC_ROLE_UNKNOWN;
    }
}

static bool is_role_interactive(FcGuiRole role) {
    switch (role) {
        case FC_ROLE_BUTTON:
        case FC_ROLE_LINK:
        case FC_ROLE_TEXTFIELD:
        case FC_ROLE_TEXTAREA:
        case FC_ROLE_SEARCHFIELD:
        case FC_ROLE_PASSWORD:
        case FC_ROLE_CHECKBOX:
        case FC_ROLE_RADIO:
        case FC_ROLE_SWITCH:
        case FC_ROLE_COMBOBOX:
        case FC_ROLE_LISTITEM:
        case FC_ROLE_TAB:
        case FC_ROLE_TREEITEM:
        case FC_ROLE_MENUITEM:
        case FC_ROLE_SLIDER:
            return true;
        default:
            return false;
    }
}

static bool is_leaf_uia_control_type(CONTROLTYPEID ct) {
    switch (ct) {
        case UIA_ImageControlTypeId:
        case UIA_TextControlTypeId:
        case UIA_ScrollBarControlTypeId:
        case UIA_SeparatorControlTypeId:
        case UIA_ProgressBarControlTypeId:
        case UIA_SliderControlTypeId:
        case UIA_CheckBoxControlTypeId:
        case UIA_RadioButtonControlTypeId:
        case UIA_ThumbControlTypeId:
        case UIA_SpinnerControlTypeId:
        case UIA_EditControlTypeId:
            return true;
        default:
            return false;
    }
}

static bool is_value_readable_control_type(CONTROLTYPEID ct) {
    switch (ct) {
        case UIA_EditControlTypeId:
        case UIA_ComboBoxControlTypeId:
        case UIA_SliderControlTypeId:
        case UIA_SpinnerControlTypeId:
        case UIA_ProgressBarControlTypeId:
        case UIA_DocumentControlTypeId:
            return true;
        default:
            return false;
    }
}

static FcGuiRect rect_to_gui_rect(const RECT &rc) {
    FcGuiRect out{};
    if (rc.right > rc.left && rc.bottom > rc.top &&
        rc.left > -100000 && rc.top > -100000 &&
        rc.right < 100000 && rc.bottom < 100000) {
        out.x = (double)rc.left;
        out.y = (double)rc.top;
        out.w = (double)(rc.right - rc.left);
        out.h = (double)(rc.bottom - rc.top);
    }
    return out;
}

static void populate_node_from_cached(IUIAutomationElement *el,
                                      const char *app_name,
                                      FcGuiAxNode *node,
                                      CONTROLTYPEID *out_ct) {
    std::memset(node, 0, sizeof(*node));
    node->parent_idx = -1;

    CONTROLTYPEID ct = 0;
    (void)el->get_CachedControlType(&ct);
    if (out_ct) *out_ct = ct;

    /* MANDATORY FAIL-CLOSED PASSWORD CHECK BEFORE TOUCHING ANY VALUE/TEXT PATTERN! */
    BOOL is_pw_raw = FALSE;
    HRESULT pw_hr = el->get_CachedIsPassword(&is_pw_raw);
    if (FAILED(pw_hr)) {
        pw_hr = el->get_CurrentIsPassword(&is_pw_raw);
    }
    bool pw_unknown = FAILED(pw_hr);
    bool is_pw_app = is_sensitive_password_app(app_name);
    bool is_password = (SUCCEEDED(pw_hr) && is_pw_raw != FALSE) ||
                       (is_pw_app && (ct == UIA_EditControlTypeId || ct == UIA_DocumentControlTypeId));

    BSTR b_name = nullptr;
    if (SUCCEEDED(el->get_CachedName(&b_name)) && b_name != nullptr) {
        std::string s = bstr_take_utf8(b_name, 512u);
        copy_cstr(node->name, sizeof(node->name), s.c_str());
    }

    BSTR b_aid = nullptr;
    if (SUCCEEDED(el->get_CachedAutomationId(&b_aid)) && b_aid != nullptr) {
        std::string s = bstr_take_utf8(b_aid, 256u);
        copy_cstr(node->identifier, sizeof(node->identifier), s.c_str());
    }

    BSTR b_loc = nullptr;
    if (SUCCEEDED(el->get_CachedLocalizedControlType(&b_loc)) && b_loc != nullptr) {
        std::string s = bstr_take_utf8(b_loc, 128u);
        copy_cstr(node->subrole, sizeof(node->subrole), s.c_str());
    }

    copy_cstr(node->raw_role, sizeof(node->raw_role), uia_control_type_name(ct));

    RECT rc{};
    if (SUCCEEDED(el->get_CachedBoundingRectangle(&rc))) {
        node->bounds = rect_to_gui_rect(rc);
    }

    uint32_t states = 0u;
    BOOL bval = FALSE;
    if (SUCCEEDED(el->get_CachedIsEnabled(&bval)) && bval != FALSE) {
        states |= FC_STATE_ENABLED;
    }
    bval = FALSE;
    if (SUCCEEDED(el->get_CachedHasKeyboardFocus(&bval)) && bval != FALSE) {
        states |= FC_STATE_FOCUSED;
    }
    bval = FALSE;
    if (SUCCEEDED(el->get_CachedIsOffscreen(&bval)) && bval != FALSE) {
        states |= FC_STATE_OFFSCREEN;
    }
    if (node->bounds.w <= 0.0 || node->bounds.h <= 0.0) {
        states |= FC_STATE_OFFSCREEN;
    }

    bool p_invoke = false;
    bool p_value = false;
    bool p_toggle = false;
    bool p_select = false;
    bool p_expand = false;
    bool p_scroll = false;
    bool p_window = false;
    bool p_readonly = false;
    bool p_selected = false;
    bool p_modal = false;
    long toggle_state = 0;
    long expand_state = 0;

    (void)get_cached_bool_prop(el, UIA_IsInvokePatternAvailablePropertyId, &p_invoke);
    (void)get_cached_bool_prop(el, UIA_IsValuePatternAvailablePropertyId, &p_value);
    (void)get_cached_bool_prop(el, UIA_IsTogglePatternAvailablePropertyId, &p_toggle);
    (void)get_cached_bool_prop(el, UIA_IsSelectionItemPatternAvailablePropertyId, &p_select);
    (void)get_cached_bool_prop(el, UIA_IsExpandCollapsePatternAvailablePropertyId, &p_expand);
    (void)get_cached_bool_prop(el, UIA_IsScrollPatternAvailablePropertyId, &p_scroll);
    (void)get_cached_bool_prop(el, UIA_IsWindowPatternAvailablePropertyId, &p_window);

    /* Gate pattern-specific properties on pattern availability so unsupported controls
     * do not pick up UIA default values (ValueIsReadOnly=TRUE, ToggleState=Indeterminate). */
    if (p_value && get_cached_bool_prop(el, UIA_ValueIsReadOnlyPropertyId, &p_readonly) && p_readonly) {
        states |= FC_STATE_READONLY;
    }
    if (p_toggle && get_cached_i4_prop(el, UIA_ToggleToggleStatePropertyId, &toggle_state)) {
        if (toggle_state == ToggleState_On) states |= FC_STATE_CHECKED;
        else if (toggle_state == ToggleState_Indeterminate) states |= FC_STATE_MIXED;
    }
    if (p_select && get_cached_bool_prop(el, UIA_SelectionItemIsSelectedPropertyId, &p_selected) && p_selected) {
        states |= FC_STATE_SELECTED;
    }
    if (p_expand && get_cached_i4_prop(el, UIA_ExpandCollapseExpandCollapseStatePropertyId, &expand_state)) {
        if (expand_state == ExpandCollapseState_Expanded ||
            expand_state == ExpandCollapseState_PartiallyExpanded) {
            states |= FC_STATE_EXPANDED;
        }
    }
    if (p_window && get_cached_bool_prop(el, UIA_WindowIsModalPropertyId, &p_modal) && p_modal) {
        states |= FC_STATE_MODAL;
    }

    uint32_t actions = 0u;
    if (p_invoke) actions |= FC_ACT_PRESS;
    if (p_value && !p_readonly) actions |= FC_ACT_SET_VALUE;
    if (p_toggle) actions |= FC_ACT_TOGGLE;
    if (p_select) actions |= FC_ACT_SELECT;
    if (p_expand) actions |= FC_ACT_EXPAND;
    if (p_scroll) actions |= FC_ACT_SCROLL;

    node->role = map_uia_role(ct, node->subrole, node->name, node->identifier,
                              actions, p_modal, is_password);

    if (is_password) {
        states |= FC_STATE_PASSWORD;
        copy_cstr(node->value, sizeof(node->value), "[REDACTED]");
    } else if (!pw_unknown && p_value && is_value_readable_control_type(ct) && !is_pw_app) {
        IUIAutomationValuePattern *val_pat = nullptr;
        if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ValuePatternId, __uuidof(IUIAutomationValuePattern),
                                              reinterpret_cast<void **>(&val_pat))) &&
            val_pat != nullptr) {
            BSTR b_val = nullptr;
            if (SUCCEEDED(val_pat->get_CurrentValue(&b_val)) && b_val != nullptr) {
                std::string sval = bstr_take_utf8(b_val, 512u);
                copy_cstr(node->value, sizeof(node->value), sval.c_str());
            }
            val_pat->Release();
        }
    }

    bool interactive = is_role_interactive(node->role) ||
                       ((actions & (FC_ACT_PRESS | FC_ACT_SET_VALUE | FC_ACT_TOGGLE |
                                    FC_ACT_SELECT | FC_ACT_EXPAND)) != 0u);
    if (node->role == FC_ROLE_WINDOW || node->role == FC_ROLE_PANE ||
        node->role == FC_ROLE_GROUP || node->role == FC_ROLE_TOOLBAR ||
        node->role == FC_ROLE_WEBAREA) {
        if ((actions & (FC_ACT_PRESS | FC_ACT_TOGGLE | FC_ACT_SELECT)) == 0u) {
            interactive = false;
        }
    }
    if (interactive && (states & FC_STATE_ENABLED) != 0u) {
        actions |= FC_ACT_FOCUS;
    }

    node->states = states;
    node->actions = actions;
    node->is_interactive = interactive;
}

static bool has_same_runtime_id(IUIAutomationElement *el, const std::vector<int> &target_rid) {
    if (!el || target_rid.empty()) return false;
    std::vector<int> cur_rid;
    if (!extract_runtime_id(el, false, cur_rid)) return false;
    return cur_rid == target_rid;
}

static IUIAutomationElement *resolve_uia_element_by_ref(IUIAutomation *uia,
                                                        IUIAutomationTreeWalker *walker,
                                                        const FcGuiAxNode *node) {
    if (!uia || !walker || !node || !node->platform_ref) return nullptr;
    const auto *ref = reinterpret_cast<const WinUiaRef *>(node->platform_ref);
    if (!ref->hwnd || !IsWindow(ref->hwnd)) return nullptr;

    DWORD cur_pid = 0u;
    (void)GetWindowThreadProcessId(ref->hwnd, &cur_pid);
    if (ref->pid != 0u && cur_pid != ref->pid) return nullptr;

    if (ref->runtime_id.empty()) {
        IUIAutomationElement *root_only = nullptr;
        if (SUCCEEDED(uia->ElementFromHandle(ref->hwnd, &root_only))) {
            return root_only;
        }
        return nullptr;
    }

    /* Fast path 1: hit-test center of cached bounding box (< 1 ms when unmoved). */
    if (node->bounds.w > 1.0 && node->bounds.h > 1.0) {
        POINT pt{};
        pt.x = (LONG)std::llround(node->bounds.x + node->bounds.w * 0.5);
        pt.y = (LONG)std::llround(node->bounds.y + node->bounds.h * 0.5);
        IUIAutomationElement *hit = nullptr;
        if (SUCCEEDED(uia->ElementFromPoint(pt, &hit)) && hit != nullptr) {
            if (has_same_runtime_id(hit, ref->runtime_id)) {
                return hit;
            }
            IUIAutomationElement *cur = hit;
            for (int up = 0; up < 4; ++up) {
                IUIAutomationElement *parent = nullptr;
                HRESULT phr = walker->GetParentElement(cur, &parent);
                cur->Release();
                cur = nullptr;
                if (FAILED(phr) || !parent) break;
                if (has_same_runtime_id(parent, ref->runtime_id)) {
                    return parent;
                }
                cur = parent;
            }
            safe_release(cur);
        }
    }

    /* Fast path 2: check root window element directly. */
    IUIAutomationElement *root = nullptr;
    if (FAILED(uia->ElementFromHandle(ref->hwnd, &root)) || !root) {
        return nullptr;
    }
    if (has_same_runtime_id(root, ref->runtime_id)) {
        return root;
    }

    /* Path 3: UIA property condition search on RuntimeId within the window. */
    IUIAutomationElement *found = nullptr;
    SAFEARRAYBOUND rgsabound{};
    rgsabound.lLbound = 0;
    rgsabound.cElements = (ULONG)ref->runtime_id.size();
    SAFEARRAY *sa = SafeArrayCreate(VT_I4, 1u, &rgsabound);
    if (sa != nullptr) {
        void *sdata = nullptr;
        if (SUCCEEDED(SafeArrayAccessData(sa, &sdata)) && sdata != nullptr) {
            std::memcpy(sdata, ref->runtime_id.data(), ref->runtime_id.size() * sizeof(int));
            (void)SafeArrayUnaccessData(sa);

            VARIANT v_rid;
            VariantInit(&v_rid);
            v_rid.vt = VT_ARRAY | VT_I4;
            v_rid.parray = sa;
            sa = nullptr; /* owned by v_rid now */

            IUIAutomationCondition *cond = nullptr;
            if (SUCCEEDED(uia->CreatePropertyCondition(UIA_RuntimeIdPropertyId, v_rid, &cond)) &&
                cond != nullptr) {
                (void)root->FindFirst(TreeScope_Subtree, cond, &found);
                cond->Release();
            }
            VariantClear(&v_rid);
        }
        if (sa != nullptr) {
            SafeArrayDestroy(sa);
        }
    }

    /* Path 4: if provider does not index RuntimeId, match by AutomationId + verify RuntimeId. */
    if (!found && node->identifier[0] != '\0') {
        std::wstring wid = utf8_to_wide(node->identifier, std::strlen(node->identifier));
        if (!wid.empty()) {
            BSTR b_aid = SysAllocStringLen(wid.c_str(), (UINT)wid.size());
            if (b_aid != nullptr) {
                VARIANT v_aid;
                VariantInit(&v_aid);
                v_aid.vt = VT_BSTR;
                v_aid.bstrVal = b_aid;

                IUIAutomationCondition *cond = nullptr;
                if (SUCCEEDED(uia->CreatePropertyCondition(UIA_AutomationIdPropertyId, v_aid, &cond)) &&
                    cond != nullptr) {
                    IUIAutomationElement *cand = nullptr;
                    if (SUCCEEDED(root->FindFirst(TreeScope_Subtree, cond, &cand)) && cand != nullptr) {
                        if (has_same_runtime_id(cand, ref->runtime_id)) {
                            found = cand;
                        } else {
                            cand->Release();
                        }
                    }
                    cond->Release();
                }
                VariantClear(&v_aid);
            }
        }
    }

    root->Release();
    return found;
}

/* =========================================================================
 * Modal Detection Helpers (Win32 + UIA WindowPattern::CurrentIsModal)
 * ========================================================================= */

static bool is_modal_hwnd_win32(HWND hwnd,
                                const std::string &app_name,
                                const std::string &cls_name,
                                HWND *out_owner,
                                const char **out_kind) {
    if (out_owner) *out_owner = nullptr;
    if (out_kind) *out_kind = "dialog";

    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd) || is_hwnd_cloaked(hwnd)) {
        return false;
    }

    if (equals_ci(app_name.c_str(), "CredentialUIBroker") ||
        equals_ci(app_name.c_str(), "Consent")) {
        if (out_kind) *out_kind = "system_prompt";
        return true;
    }

    HWND owner = GetWindow(hwnd, GW_OWNER);
    if (out_owner) *out_owner = owner;

    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

    if (cls_name == "#32770") {
        if (out_kind) *out_kind = "dialog";
        return true;
    }

    if (owner != nullptr && IsWindow(owner)) {
        if (GetWindow(owner, GW_ENABLEDPOPUP) == hwnd) {
            return true;
        }
        if (!IsWindowEnabled(owner) && (style & WS_DISABLED) == 0) {
            return true;
        }
        if ((ex_style & WS_EX_TOPMOST) != 0 && (style & WS_POPUP) != 0 &&
            (ex_style & WS_EX_TOOLWINDOW) == 0) {
            return true;
        }
        if ((ex_style & WS_EX_DLGMODALFRAME) != 0 && (style & WS_POPUP) != 0) {
            return true;
        }
    }
    return false;
}

struct EnumDialogChildCtx {
    FcGuiModalInfo *modal = nullptr;
    std::string message;
};

static BOOL CALLBACK enum_dialog_children_cb(HWND child, LPARAM lparam) {
    auto *ctx = reinterpret_cast<EnumDialogChildCtx *>(lparam);
    if (!IsWindowVisible(child)) return TRUE;

    std::string cls = get_window_class_utf8(child);
    std::string txt = get_window_title_utf8(child);
    if (txt.empty()) return TRUE;

    if (equals_ci(cls.c_str(), "Button") && ctx->modal->button_count < 8u) {
        LONG_PTR style = GetWindowLongPtrW(child, GWL_STYLE);
        LONG_PTR btype = style & BS_TYPEMASK;
        if (btype == BS_PUSHBUTTON || btype == BS_DEFPUSHBUTTON ||
            btype == BS_SPLITBUTTON || btype == BS_DEFSPLITBUTTON ||
            btype == BS_COMMANDLINK || btype == BS_DEFCOMMANDLINK) {
            std::string label = strip_mnemonic_amp(txt);
            FcGuiModalButton &btn = ctx->modal->buttons[ctx->modal->button_count++];
            std::memset(&btn, 0, sizeof(btn));
            copy_cstr(btn.label, sizeof(btn.label), label.c_str());
            btn.is_default = (btype == BS_DEFPUSHBUTTON || btype == BS_DEFSPLITBUTTON ||
                              btype == BS_DEFCOMMANDLINK);
            int ctrl_id = GetDlgCtrlID(child);
            btn.is_cancel = (ctrl_id == IDCANCEL) ||
                            equals_ci(label.c_str(), "Cancel") ||
                            equals_ci(label.c_str(), "No") ||
                            equals_ci(label.c_str(), "Close");
            RECT br{};
            if (GetWindowRect(child, &br) != FALSE) {
                btn.bounds = rect_to_gui_rect(br);
            }
        }
    } else if (equals_ci(cls.c_str(), "Static")) {
        if (!ctx->message.empty()) ctx->message += "\n";
        ctx->message += txt;
    }
    return TRUE;
}

static bool modal_list_contains(const FcGuiModalList *list, uint32_t wid, int32_t pid, const char *title) {
    for (uint32_t i = 0u; i < list->count; ++i) {
        if (wid != 0u && list->items[i].window_id == wid) return true;
        if (wid == 0u && list->items[i].pid == pid &&
            title && title[0] != '\0' && std::strcmp(list->items[i].title, title) == 0) {
            return true;
        }
    }
    return false;
}

static void add_win32_modal(FcGuiModalList *out,
                            HWND hwnd,
                            HWND parent_hwnd,
                            const char *kind) {
    if (!out || out->count >= FC_GUI_MAX_MODALS || !hwnd || !IsWindow(hwnd)) return;
    uint32_t wid = hwnd_to_u32(hwnd);
    if (modal_list_contains(out, wid, 0, nullptr)) return;

    RECT r{};
    if (!get_hwnd_extended_rect(hwnd, &r)) return;
    if ((r.right - r.left) < 20 || (r.bottom - r.top) < 20) return;

    DWORD pid = 0u;
    (void)GetWindowThreadProcessId(hwnd, &pid);
    std::string app, exe;
    query_process_names(pid, app, exe);
    if (app.empty()) app = "Window";
    if (is_excluded_shell_owner(app.c_str())) return;

    FcGuiModalInfo &m = out->items[out->count++];
    std::memset(&m, 0, sizeof(m));
    m.window_id = wid;
    m.parent_window_id = hwnd_to_u32(parent_hwnd);
    m.pid = (int32_t)pid;
    copy_cstr(m.kind, sizeof(m.kind), kind ? kind : "dialog");
    copy_cstr(m.app_name, sizeof(m.app_name), app.c_str());
    std::string title = get_window_title_utf8(hwnd);
    copy_cstr(m.title, sizeof(m.title), title.c_str());
    m.bounds = rect_to_gui_rect(r);

    EnumDialogChildCtx cctx{};
    cctx.modal = &m;
    (void)EnumChildWindows(hwnd, enum_dialog_children_cb, reinterpret_cast<LPARAM>(&cctx));
    if (!cctx.message.empty()) {
        copy_cstr(m.message, sizeof(m.message), cctx.message.c_str());
        if (equals_ci(m.kind, "dialog") && m.button_count > 0u) {
            copy_cstr(m.kind, sizeof(m.kind), "alert");
        }
    }
}

struct EnumModalsCtx {
    HWND target_hwnd = nullptr;
    DWORD target_pid = 0u;
    FcGuiModalList *out = nullptr;
};

static BOOL CALLBACK enum_modals_cb(HWND hwnd, LPARAM lparam) {
    auto *ctx = reinterpret_cast<EnumModalsCtx *>(lparam);
    if (ctx->out->count >= FC_GUI_MAX_MODALS) return FALSE;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || is_hwnd_cloaked(hwnd)) return TRUE;

    DWORD pid = 0u;
    (void)GetWindowThreadProcessId(hwnd, &pid);
    std::string app, exe;
    query_process_names(pid, app, exe);
    if (is_excluded_shell_owner(app.c_str())) return TRUE;

    std::string cls = get_window_class_utf8(hwnd);
    HWND owner = nullptr;
    const char *kind = "dialog";
    if (!is_modal_hwnd_win32(hwnd, app, cls, &owner, &kind)) {
        return TRUE;
    }

    bool is_sys = equals_ci(kind, "system_prompt");
    if (ctx->target_hwnd != nullptr && !is_sys) {
        bool relevant = (owner == ctx->target_hwnd) ||
                        (ctx->target_pid != 0u && pid == ctx->target_pid && hwnd != ctx->target_hwnd);
        if (!relevant) return TRUE;
    }

    add_win32_modal(ctx->out, hwnd, owner, kind);
    return TRUE;
}

static void populate_modal_from_uia_element(IUIAutomationElement *el,
                                            HWND fallback_parent,
                                            DWORD pid,
                                            const std::string &app_name,
                                            FcGuiModalList *out) {
    if (!el || !out || out->count >= FC_GUI_MAX_MODALS) return;

    UIA_HWND uia_hwnd = nullptr;
    (void)el->get_CurrentNativeWindowHandle(&uia_hwnd);
    HWND m_hwnd = reinterpret_cast<HWND>(uia_hwnd);
    uint32_t m_wid = hwnd_to_u32(m_hwnd);

    BSTR b_name = nullptr;
    std::string title;
    if (SUCCEEDED(el->get_CurrentName(&b_name)) && b_name != nullptr) {
        title = bstr_take_utf8(b_name, 256u);
    }

    if (modal_list_contains(out, m_wid, (int32_t)pid, title.c_str())) {
        return;
    }

    RECT rc{};
    if (FAILED(el->get_CurrentBoundingRectangle(&rc)) ||
        (rc.right - rc.left) < 20 || (rc.bottom - rc.top) < 20) {
        return;
    }

    FcGuiModalInfo &m = out->items[out->count++];
    std::memset(&m, 0, sizeof(m));
    m.window_id = m_wid;
    m.parent_window_id = hwnd_to_u32(fallback_parent);
    m.pid = (int32_t)pid;
    copy_cstr(m.kind, sizeof(m.kind),
              is_sensitive_password_app(app_name.c_str()) ? "system_prompt" : "dialog");
    copy_cstr(m.app_name, sizeof(m.app_name), app_name.empty() ? "Window" : app_name.c_str());
    copy_cstr(m.title, sizeof(m.title), title.c_str());
    m.bounds = rect_to_gui_rect(rc);

    /* Read direct children for modal buttons and message text. */
    IUIAutomationElementArray *children = nullptr;
    if (SUCCEEDED(el->GetCachedChildren(&children)) && children != nullptr) {
        int len = 0;
        (void)children->get_Length(&len);
        std::string msg;
        for (int i = 0; i < len && i < 32; ++i) {
            IUIAutomationElement *ch = nullptr;
            if (FAILED(children->GetElement(i, &ch)) || !ch) continue;
            CONTROLTYPEID ct = 0;
            (void)ch->get_CachedControlType(&ct);
            BSTR b_cname = nullptr;
            std::string cname;
            if (SUCCEEDED(ch->get_CachedName(&b_cname)) && b_cname != nullptr) {
                cname = bstr_take_utf8(b_cname, 256u);
            }
            if (ct == UIA_ButtonControlTypeId && !cname.empty() && m.button_count < 8u) {
                FcGuiModalButton &btn = m.buttons[m.button_count++];
                std::memset(&btn, 0, sizeof(btn));
                copy_cstr(btn.label, sizeof(btn.label), cname.c_str());
                btn.is_cancel = equals_ci(cname.c_str(), "Cancel") ||
                                equals_ci(cname.c_str(), "No") ||
                                equals_ci(cname.c_str(), "Close");
                btn.is_default = equals_ci(cname.c_str(), "OK") ||
                                 equals_ci(cname.c_str(), "Save") ||
                                 equals_ci(cname.c_str(), "Allow") ||
                                 equals_ci(cname.c_str(), "Continue");
                RECT brc{};
                if (SUCCEEDED(ch->get_CachedBoundingRectangle(&brc))) {
                    btn.bounds = rect_to_gui_rect(brc);
                }
            } else if (ct == UIA_TextControlTypeId && !cname.empty() && msg.size() < 240u) {
                if (!msg.empty()) msg += "\n";
                msg += cname;
            }
            ch->Release();
        }
        children->Release();
        if (!msg.empty()) {
            copy_cstr(m.message, sizeof(m.message), msg.c_str());
        }
    }
}

static void check_uia_modals_on_mta(IUIAutomation *uia, HWND inspect_hwnd, FcGuiModalList *out) {
    if (!uia || !inspect_hwnd || !IsWindow(inspect_hwnd) || !out || out->count >= FC_GUI_MAX_MODALS) {
        return;
    }

    DWORD pid = 0u;
    (void)GetWindowThreadProcessId(inspect_hwnd, &pid);
    std::string app, exe;
    query_process_names(pid, app, exe);

    IUIAutomationCacheRequest *creq = create_uia_cache_request(uia, true);
    if (!creq) return;

    IUIAutomationElement *root = nullptr;
    if (SUCCEEDED(uia->ElementFromHandleBuildCache(inspect_hwnd, creq, &root)) && root != nullptr) {
        /* Check WindowPattern::CurrentIsModal on root itself. */
        IUIAutomationWindowPattern *wp = nullptr;
        if (SUCCEEDED(root->GetCurrentPatternAs(UIA_WindowPatternId, __uuidof(IUIAutomationWindowPattern),
                                                reinterpret_cast<void **>(&wp))) &&
            wp != nullptr) {
            BOOL is_modal = FALSE;
            if (SUCCEEDED(wp->get_CurrentIsModal(&is_modal)) && is_modal != FALSE) {
                HWND owner = GetWindow(inspect_hwnd, GW_OWNER);
                populate_modal_from_uia_element(root, owner, pid, app, out);
            }
            wp->Release();
        }

        /* Check direct child window elements for in-process modal dialogs (WPF/WinUI/Electron). */
        IUIAutomationElementArray *children = nullptr;
        if (SUCCEEDED(root->GetCachedChildren(&children)) && children != nullptr) {
            int len = 0;
            (void)children->get_Length(&len);
            for (int i = 0; i < len && i < 32 && out->count < FC_GUI_MAX_MODALS; ++i) {
                IUIAutomationElement *ch = nullptr;
                if (FAILED(children->GetElement(i, &ch)) || !ch) continue;
                CONTROLTYPEID ct = 0;
                (void)ch->get_CachedControlType(&ct);
                if (ct == UIA_WindowControlTypeId) {
                    bool p_win = false;
                    bool is_modal = false;
                    if (get_cached_bool_prop(ch, UIA_IsWindowPatternAvailablePropertyId, &p_win) && p_win) {
                        (void)get_cached_bool_prop(ch, UIA_WindowIsModalPropertyId, &is_modal);
                    } else {
                        IUIAutomationWindowPattern *cwp = nullptr;
                        if (SUCCEEDED(ch->GetCurrentPatternAs(
                                UIA_WindowPatternId, __uuidof(IUIAutomationWindowPattern),
                                reinterpret_cast<void **>(&cwp))) &&
                            cwp != nullptr) {
                            BOOL bm = FALSE;
                            if (SUCCEEDED(cwp->get_CurrentIsModal(&bm)) && bm != FALSE) {
                                is_modal = true;
                            }
                            cwp->Release();
                        }
                    }
                    if (is_modal) {
                        IUIAutomationElement *ch_cached = nullptr;
                        if (SUCCEEDED(ch->BuildUpdatedCache(creq, &ch_cached)) && ch_cached != nullptr) {
                            populate_modal_from_uia_element(ch_cached, inspect_hwnd, pid, app, out);
                            ch_cached->Release();
                        } else {
                            populate_modal_from_uia_element(ch, inspect_hwnd, pid, app, out);
                        }
                    }
                }
                ch->Release();
            }
            children->Release();
        }
        root->Release();
    }
    creq->Release();
}

static void detect_modals_internal(HWND target_hwnd,
                                   FcGuiModalList *out_modals,
                                   IUIAutomation *opt_uia_on_mta) {
    std::memset(out_modals, 0, sizeof(*out_modals));

    HWND inspect_hwnd = target_hwnd;
    if (inspect_hwnd == nullptr || !IsWindow(inspect_hwnd)) {
        inspect_hwnd = GetForegroundWindow();
    }

    if (inspect_hwnd != nullptr && IsWindow(inspect_hwnd)) {
        HWND popup = GetWindow(inspect_hwnd, GW_ENABLEDPOPUP);
        if (popup != nullptr && popup != inspect_hwnd && IsWindowVisible(popup) && !is_hwnd_cloaked(popup)) {
            add_win32_modal(out_modals, popup, inspect_hwnd, "dialog");
        }
    }

    EnumModalsCtx ctx{};
    ctx.target_hwnd = (target_hwnd != nullptr && IsWindow(target_hwnd)) ? target_hwnd : nullptr;
    if (ctx.target_hwnd != nullptr) {
        (void)GetWindowThreadProcessId(ctx.target_hwnd, &ctx.target_pid);
    }
    ctx.out = out_modals;
    (void)EnumWindows(enum_modals_cb, reinterpret_cast<LPARAM>(&ctx));

    if (inspect_hwnd != nullptr && IsWindow(inspect_hwnd) && out_modals->count < FC_GUI_MAX_MODALS) {
        if (opt_uia_on_mta != nullptr) {
            check_uia_modals_on_mta(opt_uia_on_mta, inspect_hwnd, out_modals);
        } else {
            (void)uia_run([&](IUIAutomation *uia, IUIAutomationTreeWalker * /*walker*/) -> FcGuiStatus {
                check_uia_modals_on_mta(uia, inspect_hwnd, out_modals);
                return FC_GUI_OK;
            });
        }
    }
}

/* =========================================================================
 * One-Shot Capture Helpers (PrintWindow + GDI BitBlt)
 * ========================================================================= */

static void draw_os_cursor_on_dc(HDC mem_dc, LONG origin_x, LONG origin_y) {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (GetCursorInfo(&ci) == FALSE || (ci.flags & CURSOR_SHOWING) == 0u || ci.hCursor == nullptr) {
        return;
    }
    ICONINFO ii{};
    LONG hot_x = 0, hot_y = 0;
    if (GetIconInfo(ci.hCursor, &ii) != FALSE) {
        hot_x = (LONG)ii.xHotspot;
        hot_y = (LONG)ii.yHotspot;
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
    }
    (void)DrawIconEx(mem_dc,
                     (int)(ci.ptScreenPos.x - origin_x - hot_x),
                     (int)(ci.ptScreenPos.y - origin_y - hot_y),
                     ci.hCursor, 0, 0, 0u, nullptr, DI_NORMAL);
}

static bool is_bgra_subrect_all_black(const uint8_t *bits,
                                      LONG full_w,
                                      LONG off_x,
                                      LONG off_y,
                                      LONG sub_w,
                                      LONG sub_h) {
    if (!bits || sub_w <= 0 || sub_h <= 0) return true;
    LONG step_x = std::max<LONG>(1, sub_w / 16);
    LONG step_y = std::max<LONG>(1, sub_h / 16);
    for (LONG y = 0; y < sub_h; y += step_y) {
        const uint8_t *row = bits + ((size_t)(off_y + y) * (size_t)full_w + (size_t)off_x) * 4u;
        for (LONG x = 0; x < sub_w; x += step_x) {
            const uint8_t *px = row + (size_t)x * 4u;
            if ((px[0] | px[1] | px[2]) != 0u) {
                return false;
            }
        }
    }
    return true;
}

static FcGuiStatus capture_screen_rect_gdi(const RECT &cap_rc,
                                           bool include_os_cursor,
                                           uint8_t **out_bgra,
                                           uint32_t *out_w,
                                           uint32_t *out_h) {
    LONG w = cap_rc.right - cap_rc.left;
    LONG h = cap_rc.bottom - cap_rc.top;
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) {
        return FC_GUI_ERR_INVALID;
    }

    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) return FC_GUI_ERR_IO;

    HDC mem_dc = CreateCompatibleDC(screen_dc);
    if (!mem_dc) {
        ReleaseDC(nullptr, screen_dc);
        return FC_GUI_ERR_IO;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; /* top-down 32bpp BGRA */
    bmi.bmiHeader.biPlanes = 1u;
    bmi.bmiHeader.biBitCount = 32u;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *dib_bits = nullptr;
    HBITMAP hbmp = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0u);
    if (!hbmp || !dib_bits) {
        if (hbmp) DeleteObject(hbmp);
        DeleteDC(mem_dc);
        ReleaseDC(nullptr, screen_dc);
        return FC_GUI_ERR_NOMEM;
    }

    HGDIOBJ old_obj = SelectObject(mem_dc, hbmp);
    BOOL blt_ok = BitBlt(mem_dc, 0, 0, (int)w, (int)h,
                         screen_dc, (int)cap_rc.left, (int)cap_rc.top,
                         SRCCOPY | CAPTUREBLT);
    if (blt_ok != FALSE && include_os_cursor) {
        draw_os_cursor_on_dc(mem_dc, cap_rc.left, cap_rc.top);
    }
    (void)GdiFlush();

    FcGuiStatus st = FC_GUI_ERR_IO;
    if (blt_ok != FALSE) {
        size_t total_bytes = (size_t)w * (size_t)h * 4u;
        uint8_t *buf = reinterpret_cast<uint8_t *>(std::malloc(total_bytes));
        if (!buf) {
            st = FC_GUI_ERR_NOMEM;
        } else {
            std::memcpy(buf, dib_bits, total_bytes);
            for (size_t i = 3u; i < total_bytes; i += 4u) {
                buf[i] = 0xFFu;
            }
            *out_bgra = buf;
            *out_w = (uint32_t)w;
            *out_h = (uint32_t)h;
            st = FC_GUI_OK;
        }
    }

    SelectObject(mem_dc, old_obj);
    DeleteObject(hbmp);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);
    return st;
}

static bool rects_intersect(const RECT &a, const FcGuiRect &b) {
    double bx2 = b.x + b.w;
    double by2 = b.y + b.h;
    return !(bx2 <= (double)a.left || b.x >= (double)a.right ||
             by2 <= (double)a.top || b.y >= (double)a.bottom);
}

static bool win_rects_overlap(const RECT &a, const RECT &b) {
    return !(a.right <= b.left || a.left >= b.right ||
             a.bottom <= b.top || a.top >= b.bottom);
}

static bool is_hwnd_unoccluded(HWND hwnd, const RECT &ext_rc) {
    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd) || is_hwnd_cloaked(hwnd)) {
        return false;
    }
    RECT vr = get_virtual_desktop_rect();
    if (ext_rc.left < vr.left || ext_rc.top < vr.top ||
        ext_rc.right > vr.right || ext_rc.bottom > vr.bottom) {
        return false;
    }
    for (HWND prev = GetWindow(hwnd, GW_HWNDPREV); prev != nullptr; prev = GetWindow(prev, GW_HWNDPREV)) {
        if (!IsWindowVisible(prev) || IsIconic(prev) || is_hwnd_cloaked(prev)) {
            continue;
        }
        LONG_PTR ex_style = GetWindowLongPtrW(prev, GWL_EXSTYLE);
        if ((ex_style & (WS_EX_LAYERED | WS_EX_TRANSPARENT)) == (WS_EX_LAYERED | WS_EX_TRANSPARENT)) {
            continue;
        }
        if ((ex_style & WS_EX_LAYERED) != 0) {
            BYTE alpha = 255u;
            DWORD lflags = 0u;
            if (GetLayeredWindowAttributes(prev, nullptr, &alpha, &lflags) != FALSE &&
                (lflags & LWA_ALPHA) != 0u && alpha == 0u) {
                continue;
            }
        }
        RECT pr{};
        if (!get_hwnd_extended_rect(prev, &pr)) {
            continue;
        }
        if ((pr.right - pr.left) <= 1 || (pr.bottom - pr.top) <= 1) {
            continue;
        }
        if (win_rects_overlap(pr, ext_rc)) {
            return false;
        }
    }
    return true;
}

/* =========================================================================
 * AX Tree Traversal Helpers
 * ========================================================================= */

static bool was_hwnd_activated(HWND hwnd) {
    EnterCriticalSection(&g_uia_cs);
    bool found = (g_activated_web_hwnds.find(reinterpret_cast<uintptr_t>(hwnd)) !=
                  g_activated_web_hwnds.end());
    LeaveCriticalSection(&g_uia_cs);
    return found;
}

static void mark_hwnd_activated(HWND hwnd) {
    EnterCriticalSection(&g_uia_cs);
    if (g_activated_web_hwnds.size() >= 256u) {
        g_activated_web_hwnds.clear();
    }
    g_activated_web_hwnds.insert(reinterpret_cast<uintptr_t>(hwnd));
    LeaveCriticalSection(&g_uia_cs);
}

static void send_wm_getobject_wake(HWND hwnd) {
    DWORD_PTR res = 0u;
    (void)SendMessageTimeoutW(hwnd, WM_GETOBJECT, 0u, (LPARAM)OBJID_CLIENT,
                              SMTO_ABORTIFHUNG | SMTO_BLOCK, 150u, &res);
    HWND render_hwnd = FindWindowExW(hwnd, nullptr, L"Chrome_RenderWidgetHostHWND", nullptr);
    if (render_hwnd != nullptr) {
        DWORD_PTR r2 = 0u;
        (void)SendMessageTimeoutW(render_hwnd, WM_GETOBJECT, 0u, (LPARAM)OBJID_CLIENT,
                                  SMTO_ABORTIFHUNG | SMTO_BLOCK, 150u, &r2);
    }
}

struct FindPidWindowCtx {
    DWORD pid = 0u;
    HWND fg_hwnd = nullptr;
    HWND best_hwnd = nullptr;
};

static BOOL CALLBACK find_window_by_pid_cb(HWND hwnd, LPARAM lparam) {
    auto *ctx = reinterpret_cast<FindPidWindowCtx *>(lparam);
    if (!IsWindowVisible(hwnd) || is_hwnd_cloaked(hwnd)) return TRUE;

    DWORD pid = 0u;
    (void)GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;

    LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex_style & WS_EX_TOOLWINDOW) != 0 && (ex_style & WS_EX_APPWINDOW) == 0) return TRUE;

    RECT r{};
    if (!get_hwnd_extended_rect(hwnd, &r) || (r.right - r.left) < 40 || (r.bottom - r.top) < 30) {
        return TRUE;
    }

    if (hwnd == ctx->fg_hwnd) {
        ctx->best_hwnd = hwnd;
        return FALSE;
    }
    if (ctx->best_hwnd == nullptr) {
        ctx->best_hwnd = hwnd;
    }
    return TRUE;
}

static BOOL CALLBACK find_first_app_window_cb(HWND hwnd, LPARAM lparam) {
    HWND *out = reinterpret_cast<HWND *>(lparam);
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || is_hwnd_cloaked(hwnd)) return TRUE;
    LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex_style & WS_EX_TOOLWINDOW) != 0 && (ex_style & WS_EX_APPWINDOW) == 0) return TRUE;

    RECT r{};
    if (!get_hwnd_extended_rect(hwnd, &r) || (r.right - r.left) < 80 || (r.bottom - r.top) < 60) {
        return TRUE;
    }
    DWORD pid = 0u;
    (void)GetWindowThreadProcessId(hwnd, &pid);
    std::string app, exe;
    query_process_names(pid, app, exe);
    if (is_excluded_shell_owner(app.c_str())) return TRUE;
    if (get_window_title_utf8(hwnd).empty()) return TRUE;

    *out = hwnd;
    return FALSE;
}

struct AxWalkCtx {
    IUIAutomation *uia = nullptr;
    IUIAutomationTreeWalker *walker = nullptr;
    IUIAutomationCacheRequest *cache_children = nullptr;
    IUIAutomationCacheRequest *cache_elem = nullptr;
    const FcGuiAxQuery *query = nullptr;
    FcGuiAxTree *tree = nullptr;
    HWND target_hwnd = nullptr;
    DWORD target_pid = 0u;
    std::string app_name;
    uint32_t max_depth = FC_GUI_DEFAULT_AX_DEPTH;
    uint32_t max_nodes = FC_GUI_DEFAULT_AX_NODES;
    uint64_t deadline_ms = 0u;
    uint32_t next_som_id = 1u;
    bool has_explicit_filter = false;
};

static bool node_matches_explicit_filter(const FcGuiAxNode &n, const FcGuiAxQuery *q) {
    if (q->filter_role != FC_ROLE_UNKNOWN && n.role != q->filter_role) return false;
    if (q->name_contains[0] != '\0') {
        if (!contains_ci(n.name, q->name_contains) && !contains_ci(n.value, q->name_contains)) {
            return false;
        }
    }
    if (q->identifier[0] != '\0') {
        if (!equals_ci(n.identifier, q->identifier) && !contains_ci(n.identifier, q->identifier)) {
            return false;
        }
    }
    return true;
}

static bool should_emit_node(const AxWalkCtx &ctx, const FcGuiAxNode &n, uint16_t depth) {
    if (ctx.has_explicit_filter) {
        return node_matches_explicit_filter(n, ctx.query);
    }
    if (depth == 0u) return true;
    if (ctx.query->mode == FC_AX_MODE_FULL) return true;

    if (n.is_interactive) return true;
    if (n.role == FC_ROLE_DIALOG || n.role == FC_ROLE_ALERT || n.role == FC_ROLE_SHEET) {
        return true;
    }
    if (n.role == FC_ROLE_HEADING && n.name[0] != '\0') return true;
    if (ctx.query->mode == FC_AX_MODE_COMPACT) {
        if ((n.role == FC_ROLE_TEXT || n.role == FC_ROLE_IMAGE || n.role == FC_ROLE_PROGRESSBAR) &&
            (n.name[0] != '\0' || n.value[0] != '\0')) {
            return true;
        }
        if ((n.role == FC_ROLE_TOOLBAR || n.role == FC_ROLE_TABLIST || n.role == FC_ROLE_MENU ||
             n.role == FC_ROLE_LISTBOX || n.role == FC_ROLE_TABLE || n.role == FC_ROLE_TREE) &&
            n.name[0] != '\0') {
            return true;
        }
        return false;
    }
    /* FC_AX_MODE_INTERACTIVE: keep key named text/headings in addition to interactive controls. */
    if (n.role == FC_ROLE_TEXT && n.name[0] != '\0' && (n.states & FC_STATE_OFFSCREEN) == 0u) {
        return true;
    }
    return false;
}

static void walk_uia_node(AxWalkCtx &ctx,
                          IUIAutomationElement *el,
                          int32_t parent_emitted_idx,
                          uint16_t depth,
                          uint16_t child_index,
                          bool already_has_cached_children) {
    if (!el || ctx.tree->count >= ctx.max_nodes) {
        if (ctx.tree->count >= ctx.max_nodes) ctx.tree->truncated = true;
        return;
    }
    if (monotonic_ms() >= ctx.deadline_ms) {
        ctx.tree->budget_exceeded = true;
        ctx.tree->truncated = true;
        return;
    }

    FcGuiAxNode node{};
    CONTROLTYPEID ct = 0;
    populate_node_from_cached(el, ctx.app_name.c_str(), &node, &ct);

    bool is_offscreen_node = (depth > 0u && (node.states & FC_STATE_OFFSCREEN) != 0u);
    if (!ctx.query->include_offscreen && is_offscreen_node) {
        /* Skip offscreen leaf nodes immediately; offscreen zero-sized subtrees also skip. */
        if (is_leaf_uia_control_type(ct) || (node.bounds.w <= 0.0 && node.bounds.h <= 0.0)) {
            return;
        }
    }

    int32_t next_parent_idx = parent_emitted_idx;
    if ((!is_offscreen_node || ctx.query->include_offscreen) && should_emit_node(ctx, node, depth)) {
        if (ctx.tree->count >= ctx.max_nodes) {
            ctx.tree->truncated = true;
            return;
        }
        uint32_t idx = ctx.tree->count++;
        node.parent_idx = parent_emitted_idx;
        node.depth = depth;
        node.child_index = child_index;
        (void)std::snprintf(node.ref, sizeof(node.ref), "e%u", idx + 1u);
        if (node.is_interactive && (node.states & FC_STATE_OFFSCREEN) == 0u &&
            node.bounds.w > 1.0 && node.bounds.h > 1.0) {
            node.som_id = ctx.next_som_id++;
        } else {
            node.som_id = 0u;
        }

        auto *ref = new (std::nothrow) WinUiaRef();
        if (ref != nullptr) {
            ref->hwnd = ctx.target_hwnd;
            ref->pid = ctx.target_pid;
            (void)extract_runtime_id(el, true, ref->runtime_id);
            node.platform_ref = ref;
        }

        ctx.tree->nodes[idx] = node;
        next_parent_idx = (int32_t)idx;
    }

    if (depth >= ctx.max_depth || ctx.tree->count >= ctx.max_nodes) {
        return;
    }
    if (ctx.query->mode != FC_AX_MODE_FULL && depth > 0u && is_leaf_uia_control_type(ct)) {
        return;
    }
    if (monotonic_ms() >= ctx.deadline_ms) {
        ctx.tree->budget_exceeded = true;
        ctx.tree->truncated = true;
        return;
    }

    IUIAutomationElement *with_children = el;
    IUIAutomationElement *owned_updated = nullptr;
    if (!already_has_cached_children) {
        if (SUCCEEDED(el->BuildUpdatedCache(ctx.cache_children, &owned_updated)) &&
            owned_updated != nullptr) {
            with_children = owned_updated;
        } else {
            safe_release(owned_updated);
            return;
        }
    }

    IUIAutomationElementArray *children = nullptr;
    HRESULT chr = with_children->GetCachedChildren(&children);
    if (SUCCEEDED(chr) && children != nullptr) {
        int len = 0;
        (void)children->get_Length(&len);
        for (int i = 0; i < len; ++i) {
            if (ctx.tree->count >= ctx.max_nodes) {
                ctx.tree->truncated = true;
                break;
            }
            if (monotonic_ms() >= ctx.deadline_ms) {
                ctx.tree->budget_exceeded = true;
                ctx.tree->truncated = true;
                break;
            }
            IUIAutomationElement *ch = nullptr;
            if (SUCCEEDED(children->GetElement(i, &ch)) && ch != nullptr) {
                walk_uia_node(ctx, ch, next_parent_idx, (uint16_t)(depth + 1u),
                              (uint16_t)std::min<int>(i, 65535), false);
                ch->Release();
            }
        }
        children->Release();
    } else if (!already_has_cached_children) {
        /* Fallback to ControlViewWalker if a quirky provider declines cached children. */
        IUIAutomationElement *child = nullptr;
        if (SUCCEEDED(ctx.walker->GetFirstChildElementBuildCache(el, ctx.cache_elem, &child)) &&
            child != nullptr) {
            uint16_t cidx = 0u;
            while (child != nullptr) {
                if (ctx.tree->count >= ctx.max_nodes) {
                    ctx.tree->truncated = true;
                    break;
                }
                if (monotonic_ms() >= ctx.deadline_ms) {
                    ctx.tree->budget_exceeded = true;
                    ctx.tree->truncated = true;
                    break;
                }
                walk_uia_node(ctx, child, next_parent_idx, (uint16_t)(depth + 1u), cidx++, false);
                IUIAutomationElement *next = nullptr;
                HRESULT nhr = ctx.walker->GetNextSiblingElementBuildCache(child, ctx.cache_elem, &next);
                child->Release();
                child = SUCCEEDED(nhr) ? next : nullptr;
            }
            safe_release(child);
        }
    }

    safe_release(owned_updated);
}

/* =========================================================================
 * Direct Multi-Monitor Host-Coordinate Input Helpers
 * ========================================================================= */

static uint8_t map_gui_modifiers_to_md(uint8_t mods) {
    uint8_t out = (uint8_t)(mods & ~FC_MOD_PRIMARY);
    if ((mods & FC_MOD_PRIMARY) != 0u) {
        out |= MD_MOD_CTRL;
    }
    return out;
}

static void host_px_to_vdesk_abs(double px, double py, LONG *out_ax, LONG *out_ay) {
    RECT vr = get_virtual_desktop_rect();
    double vw = std::max(1.0, (double)(vr.right - vr.left));
    double vh = std::max(1.0, (double)(vr.bottom - vr.top));
    double ax = std::floor(((px - (double)vr.left) + 0.5) * 65536.0 / vw);
    double ay = std::floor(((py - (double)vr.top) + 0.5) * 65536.0 / vh);
    ax = std::max(0.0, std::min(ax, 65535.0));
    ay = std::max(0.0, std::min(ay, 65535.0));
    *out_ax = (LONG)ax;
    *out_ay = (LONG)ay;
}

static void send_raw_vk(WORD vk, bool extended, bool is_down) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = (WORD)MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = (extended ? KEYEVENTF_EXTENDEDKEY : 0u) | (is_down ? 0u : KEYEVENTF_KEYUP);
    (void)SendInput(1u, &in, sizeof(INPUT));
}

static void send_modifier_mask(uint8_t md_mods, bool is_down) {
    if (is_down) {
        if ((md_mods & MD_MOD_CTRL) != 0u) send_raw_vk(VK_LCONTROL, false, true);
        if ((md_mods & MD_MOD_SHIFT) != 0u) send_raw_vk(VK_LSHIFT, false, true);
        if ((md_mods & MD_MOD_OPT) != 0u) send_raw_vk(VK_LMENU, false, true);
        if ((md_mods & MD_MOD_CMD) != 0u) send_raw_vk(VK_LWIN, true, true);
    } else {
        if ((md_mods & MD_MOD_CMD) != 0u) send_raw_vk(VK_LWIN, true, false);
        if ((md_mods & MD_MOD_OPT) != 0u) send_raw_vk(VK_LMENU, false, false);
        if ((md_mods & MD_MOD_SHIFT) != 0u) send_raw_vk(VK_LSHIFT, false, false);
        if ((md_mods & MD_MOD_CTRL) != 0u) send_raw_vk(VK_LCONTROL, false, false);
    }
}

static bool map_extra_mac_keycode_to_win(uint16_t kc, WORD *out_vk, bool *out_ext) {
    *out_ext = false;
    switch (kc) {
        case 0x69: *out_vk = VK_F13; return true;
        case 0x6B: *out_vk = VK_F14; return true;
        case 0x71: *out_vk = VK_F15; return true;
        case 0x6A: *out_vk = VK_F16; return true;
        case 0x40: *out_vk = VK_F17; return true;
        case 0x4F: *out_vk = VK_F18; return true;
        case 0x50: *out_vk = VK_F19; return true;
        case 0x5A: *out_vk = VK_F20; return true;
        case 0x72: *out_vk = VK_INSERT; *out_ext = true; return true;
        default: return false;
    }
}

static uint8_t btn_to_mask(uint8_t btn) {
    switch (btn) {
        case MD_BTN_LEFT:   return (1u << 0);
        case MD_BTN_RIGHT:  return (1u << 1);
        case MD_BTN_MIDDLE: return (1u << 2);
        default:            return (1u << 0);
    }
}

struct EnumWindowsGuiCtx {
    HWND fg_hwnd = nullptr;
    const std::vector<WinDisplayEntry> *displays = nullptr;
    FcGuiWindowList *out = nullptr;
};

static BOOL CALLBACK enum_windows_gui_cb(HWND hwnd, LPARAM lparam) {
    auto *ctx = reinterpret_cast<EnumWindowsGuiCtx *>(lparam);
    if (ctx->out->count >= FC_GUI_MAX_WINDOWS) return FALSE;
    if (!IsWindowVisible(hwnd) || is_hwnd_cloaked(hwnd)) return TRUE;

    bool minimized = (IsIconic(hwnd) != FALSE);
    LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    std::string cls = get_window_class_utf8(hwnd);
    if (cls == "Progman" || cls == "WorkerW" || cls == "Shell_TrayWnd" ||
        cls == "Shell_SecondaryTrayWnd") {
        return TRUE;
    }

    DWORD pid = 0u;
    (void)GetWindowThreadProcessId(hwnd, &pid);
    std::string app, exe;
    query_process_names(pid, app, exe);
    if (is_excluded_shell_owner(app.c_str())) return TRUE;

    HWND modal_owner = nullptr;
    const char *modal_kind = nullptr;
    bool is_modal = is_modal_hwnd_win32(hwnd, app, cls, &modal_owner, &modal_kind);

    if (!is_modal && (ex_style & WS_EX_TOOLWINDOW) != 0 && (ex_style & WS_EX_APPWINDOW) == 0) {
        return TRUE;
    }

    std::string title = get_window_title_utf8(hwnd);
    if (title.empty() && !is_modal) {
        return TRUE;
    }

    RECT r{};
    if (minimized) {
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        if (GetWindowPlacement(hwnd, &wp) != FALSE) {
            r = wp.rcNormalPosition;
        }
    } else {
        if (!get_hwnd_extended_rect(hwnd, &r)) {
            return TRUE;
        }
        LONG w = r.right - r.left;
        LONG h = r.bottom - r.top;
        if (!is_modal && (w < 60 || h < 40)) {
            return TRUE;
        }
        if (w <= 0 || h <= 0) {
            return TRUE;
        }
    }

    if (app.empty()) app = "Window";

    HMONITOR hmon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    FcGuiWindowInfo &w = ctx->out->items[ctx->out->count++];
    std::memset(&w, 0, sizeof(w));
    w.window_id = hwnd_to_u32(hwnd);
    w.pid = (int32_t)pid;
    w.display_id = lookup_display_id(*ctx->displays, hmon);
    w.bounds = rect_to_gui_rect(r);
    w.is_focused = (hwnd == ctx->fg_hwnd);
    w.is_minimized = minimized;
    w.is_onscreen = !minimized;
    w.is_coding_app = is_coding_app_win(app.c_str());
    w.is_modal = is_modal;
    copy_cstr(w.app_name, sizeof(w.app_name), app.c_str());
    copy_cstr(w.bundle_or_exe, sizeof(w.bundle_or_exe), exe.empty() ? app.c_str() : exe.c_str());
    copy_cstr(w.title, sizeof(w.title), title.c_str());

    if (w.is_focused) {
        ctx->out->active_window_id = w.window_id;
        ctx->out->active_pid = w.pid;
    }
    return TRUE;
}

} /* namespace */

/* =========================================================================
 * Exported Platform Backend Contract (include/screen/fc_gui.h)
 * ========================================================================= */

extern "C" {

bool fc_gui_platform_available(void) {
    return true;
}

const char *fc_gui_platform_coord_space_name(void) {
    return "windows_physical_px";
}

void fc_gui_platform_get_permissions(bool *out_screen, bool *out_ax) {
    ensure_gui_init();
    if (out_screen) *out_screen = true;
    if (out_ax) *out_ax = true;
}

bool fc_gui_platform_get_cursor_host(double *out_x, double *out_y) {
    ensure_gui_init();
    POINT pt{};
    if (GetCursorPos(&pt) == FALSE) {
        return false;
    }
    if (out_x) *out_x = (double)pt.x;
    if (out_y) *out_y = (double)pt.y;
    return true;
}

FcGuiStatus fc_gui_platform_list_displays(FcGuiDisplayList *out_list) {
    if (!out_list) return FC_GUI_ERR_INVALID;
    ensure_gui_init();
    std::memset(out_list, 0, sizeof(*out_list));
    copy_cstr(out_list->coord_space_name, sizeof(out_list->coord_space_name),
              fc_gui_platform_coord_space_name());

    std::vector<WinDisplayEntry> entries;
    enumerate_displays_internal(entries);

    size_t n = std::min<size_t>(entries.size(), FC_GUI_MAX_DISPLAYS);
    for (size_t i = 0u; i < n; ++i) {
        out_list->items[i] = entries[i].info;
    }
    out_list->count = (uint32_t)n;

    RECT vr = get_virtual_desktop_rect();
    out_list->virtual_bounds.x = (double)vr.left;
    out_list->virtual_bounds.y = (double)vr.top;
    out_list->virtual_bounds.w = (double)std::max<LONG>(1, vr.right - vr.left);
    out_list->virtual_bounds.h = (double)std::max<LONG>(1, vr.bottom - vr.top);
    return FC_GUI_OK;
}

FcGuiStatus fc_gui_platform_list_windows(FcGuiWindowList *out_list) {
    if (!out_list) return FC_GUI_ERR_INVALID;
    ensure_gui_init();
    std::memset(out_list, 0, sizeof(*out_list));

    std::vector<WinDisplayEntry> displays;
    enumerate_displays_internal(displays);

    HWND fg = GetForegroundWindow();
    DWORD fg_pid = 0u;
    if (fg != nullptr) {
        (void)GetWindowThreadProcessId(fg, &fg_pid);
        out_list->active_window_id = hwnd_to_u32(fg);
        out_list->active_pid = (int32_t)fg_pid;
    }

    EnumWindowsGuiCtx ctx{};
    ctx.fg_hwnd = fg;
    ctx.displays = &displays;
    ctx.out = out_list;
    (void)EnumWindows(enum_windows_gui_cb, reinterpret_cast<LPARAM>(&ctx));
    return FC_GUI_OK;
}

FcGuiStatus fc_gui_platform_detect_modals(uint32_t target_window_id, FcGuiModalList *out_modals) {
    if (!out_modals) return FC_GUI_ERR_INVALID;
    ensure_gui_init();
    HWND target = (target_window_id != 0u) ? u32_to_hwnd(target_window_id) : nullptr;
    detect_modals_internal(target, out_modals, nullptr);
    return FC_GUI_OK;
}

FcGuiStatus fc_gui_platform_capture_frame(const FcGuiCaptureOpts *opts, FcGuiRawFrame *out_frame) {
    if (!opts || !out_frame) return FC_GUI_ERR_INVALID;
    ensure_gui_init();
    std::memset(out_frame, 0, sizeof(*out_frame));

    if (opts->wake_display) {
        md_win_wake_display();
    }

    if (opts->target == FC_CAP_WINDOW || opts->window_id != 0u) {
        HWND hwnd = u32_to_hwnd(opts->window_id);
        if (opts->window_id == 0u || !IsWindow(hwnd)) {
            return FC_GUI_ERR_NOT_FOUND;
        }
        if (IsIconic(hwnd) != FALSE) {
            return FC_GUI_ERR_NOT_ACTIONABLE;
        }

        RECT full_rc{};
        if (GetWindowRect(hwnd, &full_rc) == FALSE) {
            return FC_GUI_ERR_IO;
        }
        RECT ext_rc = full_rc;
        (void)get_hwnd_extended_rect(hwnd, &ext_rc);

        LONG full_w = full_rc.right - full_rc.left;
        LONG full_h = full_rc.bottom - full_rc.top;
        LONG ext_w = ext_rc.right - ext_rc.left;
        LONG ext_h = ext_rc.bottom - ext_rc.top;
        if (full_w <= 0 || full_h <= 0 || ext_w <= 0 || ext_h <= 0 ||
            full_w > 16384 || full_h > 16384) {
            return FC_GUI_ERR_NOT_ACTIONABLE;
        }

        HMONITOR hmon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        UINT mon_dpi = query_monitor_dpi(hmon);
        UINT win_dpi = query_window_dpi(hwnd, mon_dpi);
        bool dpi_mismatch = (win_dpi != mon_dpi && win_dpi > 0u && mon_dpi > 0u);

        uint8_t *bgra = nullptr;
        uint32_t cap_w = 0u;
        uint32_t cap_h = 0u;
        bool captured = false;

        /* For DPI-unaware / DPI-mismatched windows that are unoccluded onscreen, capture DWM's
         * exact composited physical pixels so SoM overlays align 1:1 with UIA BoundingRectangle. */
        if (dpi_mismatch && is_hwnd_unoccluded(hwnd, ext_rc)) {
            FcGuiStatus gst = capture_screen_rect_gdi(ext_rc, opts->include_os_cursor,
                                                      &bgra, &cap_w, &cap_h);
            if (gst == FC_GUI_OK && bgra != nullptr) {
                captured = true;
            }
        }

        if (!captured) {
            HDC screen_dc = GetDC(nullptr);
            if (screen_dc != nullptr) {
                HDC mem_dc = CreateCompatibleDC(screen_dc);
                if (mem_dc != nullptr) {
                    BITMAPINFO bmi{};
                    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bmi.bmiHeader.biWidth = full_w;
                    bmi.bmiHeader.biHeight = -full_h;
                    bmi.bmiHeader.biPlanes = 1u;
                    bmi.bmiHeader.biBitCount = 32u;
                    bmi.bmiHeader.biCompression = BI_RGB;

                    void *dib_bits = nullptr;
                    HBITMAP hbmp = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0u);
                    if (hbmp != nullptr && dib_bits != nullptr) {
                        HGDIOBJ old_obj = SelectObject(mem_dc, hbmp);
                        std::memset(dib_bits, 0, (size_t)full_w * (size_t)full_h * 4u);
                        BOOL pw_ok = PrintWindow(hwnd, mem_dc, PW_RENDERFULLCONTENT);
                        (void)GdiFlush();

                        const uint8_t *src_bytes = reinterpret_cast<const uint8_t *>(dib_bits);

                        /* If occluded DPI-unaware window rendered unscaled logical pixels into top-left,
                         * stretch the logical extended-frame subrect into physical ext_w x ext_h. */
                        bool need_dpi_scale = false;
                        LONG log_full_w = full_w;
                        LONG log_full_h = full_h;
                        if (pw_ok != FALSE && dpi_mismatch && win_dpi < mon_dpi) {
                            log_full_w = std::max<LONG>(1, MulDiv(full_w, (int)win_dpi, (int)mon_dpi));
                            log_full_h = std::max<LONG>(1, MulDiv(full_h, (int)win_dpi, (int)mon_dpi));
                            LONG rx = std::min<LONG>(full_w - 1, log_full_w + 4);
                            LONG by = std::min<LONG>(full_h - 1, log_full_h + 4);
                            bool right_black = (full_w > rx) &&
                                is_bgra_subrect_all_black(src_bytes, full_w, rx, 0, full_w - rx, full_h);
                            bool bottom_black = (full_h > by) &&
                                is_bgra_subrect_all_black(src_bytes, full_w, 0, by, full_w, full_h - by);
                            if (right_black && bottom_black &&
                                !is_bgra_subrect_all_black(src_bytes, full_w, 0, 0, log_full_w, log_full_h)) {
                                need_dpi_scale = true;
                            }
                        }

                        if (pw_ok != FALSE && need_dpi_scale) {
                            LONG log_off_x = std::max<LONG>(
                                0, std::min<LONG>(MulDiv(ext_rc.left - full_rc.left, (int)win_dpi, (int)mon_dpi),
                                                  log_full_w - 1));
                            LONG log_off_y = std::max<LONG>(
                                0, std::min<LONG>(MulDiv(ext_rc.top - full_rc.top, (int)win_dpi, (int)mon_dpi),
                                                  log_full_h - 1));
                            LONG log_sub_w = std::max<LONG>(
                                1, std::min<LONG>(MulDiv(ext_w, (int)win_dpi, (int)mon_dpi),
                                                  log_full_w - log_off_x));
                            LONG log_sub_h = std::max<LONG>(
                                1, std::min<LONG>(MulDiv(ext_h, (int)win_dpi, (int)mon_dpi),
                                                  log_full_h - log_off_y));

                            HDC scaled_dc = CreateCompatibleDC(screen_dc);
                            if (scaled_dc != nullptr) {
                                BITMAPINFO sbmi{};
                                sbmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                                sbmi.bmiHeader.biWidth = ext_w;
                                sbmi.bmiHeader.biHeight = -ext_h;
                                sbmi.bmiHeader.biPlanes = 1u;
                                sbmi.bmiHeader.biBitCount = 32u;
                                sbmi.bmiHeader.biCompression = BI_RGB;

                                void *scaled_bits = nullptr;
                                HBITMAP shbmp = CreateDIBSection(screen_dc, &sbmi, DIB_RGB_COLORS,
                                                                 &scaled_bits, nullptr, 0u);
                                if (shbmp != nullptr && scaled_bits != nullptr) {
                                    HGDIOBJ old_sobj = SelectObject(scaled_dc, shbmp);
                                    (void)SetStretchBltMode(scaled_dc, HALFTONE);
                                    (void)SetBrushOrgEx(scaled_dc, 0, 0, nullptr);
                                    BOOL sb_ok = StretchBlt(scaled_dc, 0, 0, (int)ext_w, (int)ext_h,
                                                            mem_dc, (int)log_off_x, (int)log_off_y,
                                                            (int)log_sub_w, (int)log_sub_h, SRCCOPY);
                                    if (sb_ok != FALSE && opts->include_os_cursor) {
                                        draw_os_cursor_on_dc(scaled_dc, ext_rc.left, ext_rc.top);
                                    }
                                    (void)GdiFlush();
                                    if (sb_ok != FALSE) {
                                        size_t total_bytes = (size_t)ext_w * (size_t)ext_h * 4u;
                                        bgra = reinterpret_cast<uint8_t *>(std::malloc(total_bytes));
                                        if (bgra != nullptr) {
                                            std::memcpy(bgra, scaled_bits, total_bytes);
                                            for (size_t i = 3u; i < total_bytes; i += 4u) {
                                                bgra[i] = 0xFFu;
                                            }
                                            cap_w = (uint32_t)ext_w;
                                            cap_h = (uint32_t)ext_h;
                                            captured = true;
                                        }
                                    }
                                    SelectObject(scaled_dc, old_sobj);
                                    DeleteObject(shbmp);
                                } else if (shbmp != nullptr) {
                                    DeleteObject(shbmp);
                                }
                                DeleteDC(scaled_dc);
                            }
                        } else {
                            LONG off_x = std::max<LONG>(0, std::min<LONG>(ext_rc.left - full_rc.left, full_w - 1));
                            LONG off_y = std::max<LONG>(0, std::min<LONG>(ext_rc.top - full_rc.top, full_h - 1));
                            LONG sub_w = std::min<LONG>(ext_w, full_w - off_x);
                            LONG sub_h = std::min<LONG>(ext_h, full_h - off_y);

                            if (pw_ok != FALSE && sub_w > 0 && sub_h > 0 &&
                                !is_bgra_subrect_all_black(src_bytes, full_w, off_x, off_y, sub_w, sub_h)) {
                                if (opts->include_os_cursor) {
                                    draw_os_cursor_on_dc(mem_dc, full_rc.left, full_rc.top);
                                    (void)GdiFlush();
                                }
                                size_t row_bytes = (size_t)sub_w * 4u;
                                size_t total_bytes = row_bytes * (size_t)sub_h;
                                bgra = reinterpret_cast<uint8_t *>(std::malloc(total_bytes));
                                if (bgra != nullptr) {
                                    for (LONG y = 0; y < sub_h; ++y) {
                                        const uint8_t *srow = src_bytes +
                                            ((size_t)(off_y + y) * (size_t)full_w + (size_t)off_x) * 4u;
                                        uint8_t *drow = bgra + (size_t)y * row_bytes;
                                        std::memcpy(drow, srow, row_bytes);
                                        for (size_t x = 3u; x < row_bytes; x += 4u) {
                                            drow[x] = 0xFFu;
                                        }
                                    }
                                    cap_w = (uint32_t)sub_w;
                                    cap_h = (uint32_t)sub_h;
                                    captured = true;
                                }
                            }
                        }

                        SelectObject(mem_dc, old_obj);
                        DeleteObject(hbmp);
                    } else if (hbmp != nullptr) {
                        DeleteObject(hbmp);
                    }
                    DeleteDC(mem_dc);
                }
                ReleaseDC(nullptr, screen_dc);
            }
        }

        if (!captured) {
            if (!IsWindowVisible(hwnd)) {
                return FC_GUI_ERR_IO;
            }
            FcGuiStatus gst = capture_screen_rect_gdi(ext_rc, opts->include_os_cursor,
                                                      &bgra, &cap_w, &cap_h);
            if (gst != FC_GUI_OK) {
                return gst;
            }
        }

        out_frame->bgra = bgra;
        out_frame->width = cap_w;
        out_frame->height = cap_h;
        out_frame->stride = cap_w * 4u;
        copy_cstr(out_frame->transform.coord_space_name,
                  sizeof(out_frame->transform.coord_space_name),
                  fc_gui_platform_coord_space_name());
        out_frame->transform.origin_x = (double)ext_rc.left;
        out_frame->transform.origin_y = (double)ext_rc.top;
        out_frame->transform.source_w = (double)cap_w;
        out_frame->transform.source_h = (double)cap_h;
        out_frame->transform.backing_w = cap_w;
        out_frame->transform.backing_h = cap_h;
        out_frame->transform.image_w = cap_w;
        out_frame->transform.image_h = cap_h;
        out_frame->transform.dpi_scale = (double)mon_dpi / 96.0;
        out_frame->transform.display_id = 0u;
        out_frame->transform.window_id = opts->window_id;
        out_frame->transform.cropped = true;
        return FC_GUI_OK;
    }

    /* Display or all-displays capture via GDI BitBlt(SRCCOPY | CAPTUREBLT). */
    std::vector<WinDisplayEntry> displays;
    enumerate_displays_internal(displays);

    RECT cap_rc{};
    uint32_t out_disp_id = 0u;
    double dpi_scale = displays.empty() ? 1.0 : displays[0].info.dpi_scale;

    if (opts->target == FC_CAP_ALL_DISPLAYS) {
        cap_rc = get_virtual_desktop_rect();
        out_disp_id = 0u;
    } else if (opts->target == FC_CAP_DISPLAY_ID && opts->display_id != 0u) {
        bool found = false;
        for (const auto &d : displays) {
            if (d.info.display_id == opts->display_id) {
                cap_rc = d.rc_monitor;
                out_disp_id = d.info.display_id;
                dpi_scale = d.info.dpi_scale;
                found = true;
                break;
            }
        }
        if (!found) {
            return FC_GUI_ERR_NOT_FOUND;
        }
    } else {
        if (!displays.empty()) {
            cap_rc = displays[0].rc_monitor;
            out_disp_id = displays[0].info.display_id;
            dpi_scale = displays[0].info.dpi_scale;
        } else {
            cap_rc = get_virtual_desktop_rect();
            out_disp_id = 1u;
        }
        /* If caller requests a host region outside primary monitor, expand to virtual desktop. */
        if (opts->has_region && opts->region.w > 0.0 && opts->region.h > 0.0 &&
            !rects_intersect(cap_rc, opts->region)) {
            cap_rc = get_virtual_desktop_rect();
            out_disp_id = 0u;
        }
    }

    uint8_t *bgra = nullptr;
    uint32_t cap_w = 0u;
    uint32_t cap_h = 0u;
    FcGuiStatus gst = capture_screen_rect_gdi(cap_rc, opts->include_os_cursor,
                                              &bgra, &cap_w, &cap_h);
    if (gst != FC_GUI_OK) {
        return gst;
    }

    out_frame->bgra = bgra;
    out_frame->width = cap_w;
    out_frame->height = cap_h;
    out_frame->stride = cap_w * 4u;
    copy_cstr(out_frame->transform.coord_space_name,
              sizeof(out_frame->transform.coord_space_name),
              fc_gui_platform_coord_space_name());
    out_frame->transform.origin_x = (double)cap_rc.left;
    out_frame->transform.origin_y = (double)cap_rc.top;
    out_frame->transform.source_w = (double)cap_w;
    out_frame->transform.source_h = (double)cap_h;
    out_frame->transform.backing_w = cap_w;
    out_frame->transform.backing_h = cap_h;
    out_frame->transform.image_w = cap_w;
    out_frame->transform.image_h = cap_h;
    out_frame->transform.dpi_scale = dpi_scale;
    out_frame->transform.display_id = out_disp_id;
    out_frame->transform.window_id = 0u;
    out_frame->transform.cropped = false;
    return FC_GUI_OK;
}

FcGuiStatus fc_gui_platform_encode_image(const uint8_t *bgra,
                                         uint32_t width,
                                         uint32_t height,
                                         uint32_t stride,
                                         FcGuiImageFormat format,
                                         uint8_t jpeg_quality,
                                         FcGuiEncodedImage *out_img) {
    if (!bgra || !out_img || width == 0u || height == 0u ||
        width > 16384u || height > 16384u || stride < width * 4u) {
        return FC_GUI_ERR_INVALID;
    }
    uint64_t buf_bytes64 = (uint64_t)stride * (uint64_t)height;
    if (buf_bytes64 > 0x7FFFFFFFu) {
        return FC_GUI_ERR_INVALID;
    }
    ensure_gui_init();
    std::memset(out_img, 0, sizeof(*out_img));

    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool com_init = SUCCEEDED(com_hr);

    IWICImagingFactory *factory = nullptr;
    IStream *stream = nullptr;
    IWICBitmapEncoder *encoder = nullptr;
    IWICBitmapFrameEncode *frame_enc = nullptr;
    IPropertyBag2 *prop_bag = nullptr;
    IWICBitmap *src_bmp = nullptr;
    IWICFormatConverter *conv = nullptr;
    FcGuiStatus st = FC_GUI_ERR_IO;

    do {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    __uuidof(IWICImagingFactory),
                                    reinterpret_cast<void **>(&factory))) || !factory) {
            break;
        }
        if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream) {
            break;
        }

        const GUID container = (format == FC_IMG_PNG) ? GUID_ContainerFormatPng
                                                      : GUID_ContainerFormatJpeg;
        if (FAILED(factory->CreateEncoder(container, nullptr, &encoder)) || !encoder) {
            break;
        }
        if (FAILED(encoder->Initialize(stream, WICBitmapEncoderNoCache))) {
            break;
        }
        if (FAILED(encoder->CreateNewFrame(&frame_enc, &prop_bag)) || !frame_enc) {
            break;
        }

        if (format == FC_IMG_JPEG && prop_bag != nullptr) {
            uint8_t q = (jpeg_quality == 0u) ? (uint8_t)FC_GUI_DEFAULT_JPEG_QUALITY : jpeg_quality;
            if (q > 100u) q = 100u;
            PROPBAG2 opt{};
            opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT val;
            VariantInit(&val);
            val.vt = VT_R4;
            val.fltVal = (float)q / 100.0f;
            (void)prop_bag->Write(1u, &opt, &val);
            VariantClear(&val);
        }

        if (FAILED(frame_enc->Initialize(prop_bag))) {
            break;
        }
        if (FAILED(frame_enc->SetSize(width, height))) {
            break;
        }

        if (format == FC_IMG_PNG) {
            WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
            if (FAILED(frame_enc->SetPixelFormat(&pf))) {
                break;
            }
            if (IsEqualGUID(pf, GUID_WICPixelFormat32bppBGRA)) {
                if (FAILED(frame_enc->WritePixels(height, stride, (UINT)buf_bytes64,
                                                  const_cast<BYTE *>(bgra)))) {
                    break;
                }
            } else {
                if (FAILED(factory->CreateBitmapFromMemory(
                        width, height, GUID_WICPixelFormat32bppBGRA, stride, (UINT)buf_bytes64,
                        const_cast<BYTE *>(bgra), &src_bmp)) || !src_bmp) {
                    break;
                }
                if (FAILED(factory->CreateFormatConverter(&conv)) || !conv) {
                    break;
                }
                if (FAILED(conv->Initialize(src_bmp, pf, WICBitmapDitherTypeNone,
                                            nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                    break;
                }
                if (FAILED(frame_enc->WriteSource(conv, nullptr))) {
                    break;
                }
            }
        } else {
            /* JPEG requires 24bpp BGR (no alpha channel). */
            WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
            if (FAILED(frame_enc->SetPixelFormat(&pf))) {
                break;
            }
            if (FAILED(factory->CreateBitmapFromMemory(
                    width, height, GUID_WICPixelFormat32bppBGRA, stride, (UINT)buf_bytes64,
                    const_cast<BYTE *>(bgra), &src_bmp)) || !src_bmp) {
                break;
            }
            if (FAILED(factory->CreateFormatConverter(&conv)) || !conv) {
                break;
            }
            if (FAILED(conv->Initialize(src_bmp, pf, WICBitmapDitherTypeNone,
                                        nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                break;
            }
            if (FAILED(frame_enc->WriteSource(conv, nullptr))) {
                break;
            }
        }

        if (FAILED(frame_enc->Commit()) || FAILED(encoder->Commit())) {
            break;
        }

        LARGE_INTEGER zero{};
        ULARGE_INTEGER end_pos{};
        if (FAILED(stream->Seek(zero, STREAM_SEEK_END, &end_pos)) || end_pos.QuadPart == 0u ||
            end_pos.QuadPart > (64ULL * 1024ULL * 1024ULL)) {
            break;
        }

        HGLOBAL hmem = nullptr;
        if (FAILED(GetHGlobalFromStream(stream, &hmem)) || !hmem) {
            break;
        }

        size_t out_len = (size_t)end_pos.QuadPart;
        void *locked = GlobalLock(hmem);
        if (!locked) {
            break;
        }
        uint8_t *copy = reinterpret_cast<uint8_t *>(std::malloc(out_len));
        if (!copy) {
            GlobalUnlock(hmem);
            st = FC_GUI_ERR_NOMEM;
            break;
        }
        std::memcpy(copy, locked, out_len);
        GlobalUnlock(hmem);

        out_img->bytes = copy;
        out_img->len = out_len;
        out_img->format = format;
        out_img->mime_type = (format == FC_IMG_PNG) ? "image/png" : "image/jpeg";
        st = FC_GUI_OK;
    } while (false);

    safe_release(conv);
    safe_release(src_bmp);
    safe_release(prop_bag);
    safe_release(frame_enc);
    safe_release(encoder);
    safe_release(stream);
    safe_release(factory);
    if (com_init) {
        CoUninitialize();
    }
    return st;
}

} /* extern "C" */

/* =========================================================================
 * Native Zero-Dependency Windows.Media.Ocr (Inbox WinRT On MTA Thread)
 * ========================================================================= */

namespace {

static constexpr DWORD kWinOcrTimeoutMs = 8000u;

struct WinRtHStringRef {
    HSTRING_HEADER hdr{};
    HSTRING hstr = nullptr;
    bool ok = false;

    explicit WinRtHStringRef(const wchar_t *s) {
        if (s != nullptr && g_win_create_str_ref != nullptr) {
            size_t slen = std::wcslen(s);
            if (slen <= 0xFFFFFFFFu) {
                ok = SUCCEEDED(g_win_create_str_ref(s, (UINT32)slen, &hdr, &hstr));
            }
        }
    }
};

class WinOcrCompletedHandler final
    : public ABI::Windows::Foundation::IAsyncOperationCompletedHandler<
          ABI::Windows::Media::Ocr::OcrResult *> {
    volatile LONG ref_ = 1;
    HANDLE ev_ = nullptr;

    ~WinOcrCompletedHandler() {
        if (ev_ != nullptr) {
            CloseHandle(ev_);
            ev_ = nullptr;
        }
    }

public:
    /* Takes ownership of ev so it stays valid until both caller and WinRT drop all refs. */
    explicit WinOcrCompletedHandler(HANDLE ev) : ev_(ev) {}

    HANDLE event_handle() const { return ev_; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IAgileObject) ||
            IsEqualIID(riid, __uuidof(ABI::Windows::Foundation::IAsyncOperationCompletedHandler<
                                      ABI::Windows::Media::Ocr::OcrResult *>))) {
            *ppv = static_cast<ABI::Windows::Foundation::IAsyncOperationCompletedHandler<
                ABI::Windows::Media::Ocr::OcrResult *> *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return (ULONG)InterlockedIncrement(&ref_);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (r == 0u) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE Invoke(
        ABI::Windows::Foundation::IAsyncOperation<ABI::Windows::Media::Ocr::OcrResult *> * /*op*/,
        AsyncStatus /*status*/) override {
        if (ev_ != nullptr) {
            SetEvent(ev_);
        }
        return S_OK;
    }
};

static std::string winrt_hstring_to_utf8(HSTRING hs) {
    if (!hs || !g_win_get_str_buf) return std::string();
    UINT32 slen = 0u;
    PCWSTR wstr = g_win_get_str_buf(hs, &slen);
    if (!wstr || slen == 0u) return std::string();
    return wide_to_utf8(wstr, (int)slen);
}

static bool starts_with_ci(const char *str, const char *prefix) {
    if (!str || !prefix || !prefix[0]) return false;
    while (*prefix) {
        if (!*str) return false;
        if (std::tolower((unsigned char)*str) != std::tolower((unsigned char)*prefix)) {
            return false;
        }
        ++str;
        ++prefix;
    }
    return true;
}

static ABI::Windows::Media::Ocr::IOcrEngine *create_winrt_ocr_engine(
    ABI::Windows::Media::Ocr::IOcrEngineStatics *ocr_stat,
    const char *language_hint) {
    if (!ocr_stat) return nullptr;
    ABI::Windows::Media::Ocr::IOcrEngine *engine = nullptr;

    if (language_hint != nullptr && language_hint[0] != '\0') {
        std::wstring wtag = utf8_to_wide(language_hint, std::strlen(language_hint));
        if (!wtag.empty()) {
            ABI::Windows::Globalization::ILanguageFactory *lang_fac = nullptr;
            WinRtHStringRef hs_lang_cls(RuntimeClass_Windows_Globalization_Language);
            if (hs_lang_cls.ok &&
                SUCCEEDED(g_ro_get_activation_factory(
                    hs_lang_cls.hstr, __uuidof(ABI::Windows::Globalization::ILanguageFactory),
                    reinterpret_cast<void **>(&lang_fac))) &&
                lang_fac != nullptr) {
                WinRtHStringRef hs_tag(wtag.c_str());
                ABI::Windows::Globalization::ILanguage *lang = nullptr;
                if (hs_tag.ok && SUCCEEDED(lang_fac->CreateLanguage(hs_tag.hstr, &lang)) &&
                    lang != nullptr) {
                    boolean supported = 0;
                    if (SUCCEEDED(ocr_stat->IsLanguageSupported(lang, &supported)) && supported) {
                        (void)ocr_stat->TryCreateFromLanguage(lang, &engine);
                    }
                    lang->Release();
                }
                lang_fac->Release();
            }
        }

        /* Prefix match against available recognizer languages (e.g. "en" -> "en-US"). */
        if (!engine) {
            ABI::Windows::Foundation::Collections::IVectorView<
                ABI::Windows::Globalization::Language *> *langs = nullptr;
            if (SUCCEEDED(ocr_stat->get_AvailableRecognizerLanguages(&langs)) && langs != nullptr) {
                unsigned int cnt = 0u;
                (void)langs->get_Size(&cnt);
                for (unsigned int i = 0u; i < cnt && !engine; ++i) {
                    ABI::Windows::Globalization::ILanguage *lang = nullptr;
                    if (FAILED(langs->GetAt(i, &lang)) || !lang) continue;
                    HSTRING htag = nullptr;
                    if (SUCCEEDED(lang->get_LanguageTag(&htag)) && htag != nullptr) {
                        std::string tag = winrt_hstring_to_utf8(htag);
                        g_win_delete_str(htag);
                        if (starts_with_ci(tag.c_str(), language_hint)) {
                            (void)ocr_stat->TryCreateFromLanguage(lang, &engine);
                        }
                    }
                    lang->Release();
                }
                langs->Release();
            }
        }
    }

    if (!engine) {
        (void)ocr_stat->TryCreateFromUserProfileLanguages(&engine);
    }

    if (!engine) {
        ABI::Windows::Foundation::Collections::IVectorView<
            ABI::Windows::Globalization::Language *> *langs = nullptr;
        if (SUCCEEDED(ocr_stat->get_AvailableRecognizerLanguages(&langs)) && langs != nullptr) {
            unsigned int cnt = 0u;
            (void)langs->get_Size(&cnt);
            for (unsigned int i = 0u; i < cnt && !engine; ++i) {
                ABI::Windows::Globalization::ILanguage *lang = nullptr;
                if (SUCCEEDED(langs->GetAt(i, &lang)) && lang != nullptr) {
                    (void)ocr_stat->TryCreateFromLanguage(lang, &engine);
                    lang->Release();
                }
            }
            langs->Release();
        }
    }

    return engine;
}

static void downscale_bgra_bilinear_for_ocr(const uint8_t *src,
                                            uint32_t sw,
                                            uint32_t sh,
                                            uint32_t sstride,
                                            uint8_t *dst,
                                            uint32_t dw,
                                            uint32_t dh) {
    for (uint32_t y = 0u; y < dh; ++y) {
        double sy_f = ((double)y + 0.5) * (double)sh / (double)dh - 0.5;
        if (sy_f < 0.0) sy_f = 0.0;
        uint32_t sy0 = (uint32_t)sy_f;
        uint32_t sy1 = (sy0 + 1u < sh) ? (sy0 + 1u) : (sh - 1u);
        double fy = sy_f - (double)sy0;
        const uint8_t *row0 = src + (size_t)sy0 * sstride;
        const uint8_t *row1 = src + (size_t)sy1 * sstride;
        uint8_t *drow = dst + (size_t)y * (size_t)dw * 4u;

        for (uint32_t x = 0u; x < dw; ++x) {
            double sx_f = ((double)x + 0.5) * (double)sw / (double)dw - 0.5;
            if (sx_f < 0.0) sx_f = 0.0;
            uint32_t sx0 = (uint32_t)sx_f;
            uint32_t sx1 = (sx0 + 1u < sw) ? (sx0 + 1u) : (sw - 1u);
            double fx = sx_f - (double)sx0;

            const uint8_t *p00 = row0 + (size_t)sx0 * 4u;
            const uint8_t *p10 = row0 + (size_t)sx1 * 4u;
            const uint8_t *p01 = row1 + (size_t)sx0 * 4u;
            const uint8_t *p11 = row1 + (size_t)sx1 * 4u;
            uint8_t *dp = drow + (size_t)x * 4u;

            for (int c = 0; c < 3; ++c) {
                double top = (double)p00[c] + ((double)p10[c] - (double)p00[c]) * fx;
                double bot = (double)p01[c] + ((double)p11[c] - (double)p01[c]) * fx;
                double val = top + (bot - top) * fy;
                int iv = (int)(val + 0.5);
                if (iv < 0) iv = 0;
                if (iv > 255) iv = 255;
                dp[c] = (uint8_t)iv;
            }
            dp[3] = 0xFFu;
        }
    }
}

} /* namespace */

extern "C" {

FcGuiStatus fc_gui_platform_ocr(const FcGuiRawFrame *frame,
                                bool accurate,
                                const char *language_hint,
                                FcGuiOcrResult *out_ocr) {
    (void)accurate;
    if (!frame || !frame->bgra || frame->width == 0u || frame->height == 0u ||
        frame->stride < frame->width * 4u || !out_ocr) {
        return FC_GUI_ERR_INVALID;
    }
    ensure_gui_init();
    std::memset(out_ocr, 0, sizeof(*out_ocr));
    copy_cstr(out_ocr->engine, sizeof(out_ocr->engine), "windows_ocr");

    if (!g_ro_get_activation_factory || !g_win_create_str_ref ||
        !g_win_delete_str || !g_win_get_str_buf) {
        copy_cstr(out_ocr->engine, sizeof(out_ocr->engine), "none");
        return FC_GUI_ERR_UNSUPPORTED;
    }

    uint64_t start_ms = monotonic_ms();

    FcGuiStatus st = uia_run([&](IUIAutomation * /*uia*/,
                                 IUIAutomationTreeWalker * /*walker*/) -> FcGuiStatus {
        ABI::Windows::Media::Ocr::IOcrEngineStatics *ocr_stat = nullptr;
        ABI::Windows::Media::Ocr::IOcrEngine *engine = nullptr;
        ABI::Windows::Storage::Streams::IBufferFactory *buf_fac = nullptr;
        ABI::Windows::Storage::Streams::IBuffer *ibuf = nullptr;
        Windows::Storage::Streams::IBufferByteAccess *bba = nullptr;
        ABI::Windows::Graphics::Imaging::ISoftwareBitmapStatics *sb_stat = nullptr;
        ABI::Windows::Graphics::Imaging::ISoftwareBitmap *sb = nullptr;
        ABI::Windows::Foundation::IAsyncOperation<ABI::Windows::Media::Ocr::OcrResult *> *op = nullptr;
        ABI::Windows::Media::Ocr::IOcrResult *res = nullptr;
        ABI::Windows::Foundation::Collections::IVectorView<ABI::Windows::Media::Ocr::OcrLine *> *lines = nullptr;
        WinOcrCompletedHandler *handler = nullptr;
        bool timed_out = false;
        FcGuiStatus inner_st = FC_GUI_ERR_IO;

        do {
            WinRtHStringRef hs_ocr_cls(RuntimeClass_Windows_Media_Ocr_OcrEngine);
            if (!hs_ocr_cls.ok ||
                FAILED(g_ro_get_activation_factory(
                    hs_ocr_cls.hstr, __uuidof(ABI::Windows::Media::Ocr::IOcrEngineStatics),
                    reinterpret_cast<void **>(&ocr_stat))) || !ocr_stat) {
                inner_st = FC_GUI_ERR_UNSUPPORTED;
                break;
            }

            engine = create_winrt_ocr_engine(ocr_stat, language_hint);
            if (!engine) {
                inner_st = FC_GUI_ERR_UNSUPPORTED;
                break;
            }

            UINT32 max_dim = 4096u;
            (void)ocr_stat->get_MaxImageDimension(&max_dim);
            if (max_dim < 256u) max_dim = 2600u;

            uint32_t ocr_w = frame->width;
            uint32_t ocr_h = frame->height;
            double scale_x = 1.0;
            double scale_y = 1.0;
            if (ocr_w > max_dim || ocr_h > max_dim) {
                double ratio = std::min((double)max_dim / (double)ocr_w,
                                        (double)max_dim / (double)ocr_h);
                ocr_w = std::max<uint32_t>(1u, (uint32_t)std::floor((double)ocr_w * ratio));
                ocr_h = std::max<uint32_t>(1u, (uint32_t)std::floor((double)ocr_h * ratio));
                scale_x = (double)frame->width / (double)ocr_w;
                scale_y = (double)frame->height / (double)ocr_h;
            }

            uint64_t byte_len64 = (uint64_t)ocr_w * (uint64_t)ocr_h * 4u;
            if (byte_len64 == 0u || byte_len64 > (128ULL * 1024ULL * 1024ULL)) {
                inner_st = FC_GUI_ERR_INVALID;
                break;
            }

            WinRtHStringRef hs_buf_cls(RuntimeClass_Windows_Storage_Streams_Buffer);
            if (!hs_buf_cls.ok ||
                FAILED(g_ro_get_activation_factory(
                    hs_buf_cls.hstr, __uuidof(ABI::Windows::Storage::Streams::IBufferFactory),
                    reinterpret_cast<void **>(&buf_fac))) || !buf_fac) {
                break;
            }
            if (FAILED(buf_fac->Create((UINT32)byte_len64, &ibuf)) || !ibuf) {
                inner_st = FC_GUI_ERR_NOMEM;
                break;
            }
            if (FAILED(ibuf->put_Length((UINT32)byte_len64))) {
                break;
            }
            if (FAILED(ibuf->QueryInterface(__uuidof(Windows::Storage::Streams::IBufferByteAccess),
                                            reinterpret_cast<void **>(&bba))) || !bba) {
                break;
            }
            byte *dst_px = nullptr;
            if (FAILED(bba->Buffer(&dst_px)) || !dst_px) {
                break;
            }

            if (ocr_w == frame->width && ocr_h == frame->height) {
                size_t row_bytes = (size_t)ocr_w * 4u;
                for (uint32_t y = 0u; y < ocr_h; ++y) {
                    std::memcpy(dst_px + (size_t)y * row_bytes,
                                frame->bgra + (size_t)y * frame->stride,
                                row_bytes);
                }
            } else {
                downscale_bgra_bilinear_for_ocr(frame->bgra, frame->width, frame->height,
                                                frame->stride, dst_px, ocr_w, ocr_h);
            }
            safe_release(bba);

            WinRtHStringRef hs_sb_cls(RuntimeClass_Windows_Graphics_Imaging_SoftwareBitmap);
            if (!hs_sb_cls.ok ||
                FAILED(g_ro_get_activation_factory(
                    hs_sb_cls.hstr, __uuidof(ABI::Windows::Graphics::Imaging::ISoftwareBitmapStatics),
                    reinterpret_cast<void **>(&sb_stat))) || !sb_stat) {
                break;
            }
            if (FAILED(sb_stat->CreateCopyFromBuffer(
                    ibuf, ABI::Windows::Graphics::Imaging::BitmapPixelFormat_Bgra8,
                    (INT32)ocr_w, (INT32)ocr_h, &sb)) || !sb) {
                break;
            }

            HANDLE raw_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!raw_ev) {
                inner_st = FC_GUI_ERR_NOMEM;
                break;
            }
            handler = new (std::nothrow) WinOcrCompletedHandler(raw_ev);
            if (!handler) {
                CloseHandle(raw_ev);
                inner_st = FC_GUI_ERR_NOMEM;
                break;
            }

            if (FAILED(engine->RecognizeAsync(sb, &op)) || !op) {
                break;
            }
            if (FAILED(op->put_Completed(handler))) {
                break;
            }

            DWORD wr = WaitForSingleObject(handler->event_handle(), kWinOcrTimeoutMs);
            if (wr != WAIT_OBJECT_0) {
                timed_out = true;
                IAsyncInfo *ainfo = nullptr;
                if (SUCCEEDED(op->QueryInterface(__uuidof(IAsyncInfo),
                                                 reinterpret_cast<void **>(&ainfo))) && ainfo) {
                    (void)ainfo->Cancel();
                    ainfo->Release();
                }
                inner_st = FC_GUI_ERR_TIMEOUT;
                break;
            }

            IAsyncInfo *ainfo = nullptr;
            AsyncStatus astatus = AsyncStatus::Error;
            if (SUCCEEDED(op->QueryInterface(__uuidof(IAsyncInfo),
                                             reinterpret_cast<void **>(&ainfo))) && ainfo) {
                (void)ainfo->get_Status(&astatus);
                ainfo->Release();
            }
            if (astatus != AsyncStatus::Completed) {
                inner_st = (astatus == AsyncStatus::Canceled) ? FC_GUI_ERR_CANCELLED : FC_GUI_ERR_IO;
                break;
            }

            if (FAILED(op->GetResults(&res)) || !res) {
                break;
            }
            if (FAILED(res->get_Lines(&lines)) || !lines) {
                break;
            }

            unsigned int raw_cnt = 0u;
            (void)lines->get_Size(&raw_cnt);
            uint32_t cap = std::min<uint32_t>((uint32_t)raw_cnt, FC_GUI_MAX_OCR_LINES);
            if (cap > 0u) {
                out_ocr->lines = reinterpret_cast<FcGuiOcrLine *>(
                    std::calloc(cap, sizeof(FcGuiOcrLine)));
                if (!out_ocr->lines) {
                    inner_st = FC_GUI_ERR_NOMEM;
                    break;
                }
                out_ocr->capacity = cap;
            }

            for (unsigned int i = 0u; i < raw_cnt && out_ocr->count < cap; ++i) {
                ABI::Windows::Media::Ocr::IOcrLine *line = nullptr;
                if (FAILED(lines->GetAt(i, &line)) || !line) continue;

                HSTRING htxt = nullptr;
                std::string text;
                if (SUCCEEDED(line->get_Text(&htxt)) && htxt != nullptr) {
                    text = winrt_hstring_to_utf8(htxt);
                    g_win_delete_str(htxt);
                }

                double min_x = 1e30;
                double min_y = 1e30;
                double max_x = -1e30;
                double max_y = -1e30;
                bool has_box = false;

                ABI::Windows::Foundation::Collections::IVectorView<
                    ABI::Windows::Media::Ocr::OcrWord *> *words = nullptr;
                if (SUCCEEDED(line->get_Words(&words)) && words != nullptr) {
                    unsigned int wcnt = 0u;
                    (void)words->get_Size(&wcnt);
                    for (unsigned int j = 0u; j < wcnt; ++j) {
                        ABI::Windows::Media::Ocr::IOcrWord *word = nullptr;
                        if (FAILED(words->GetAt(j, &word)) || !word) continue;
                        ABI::Windows::Foundation::Rect br{};
                        if (SUCCEEDED(word->get_BoundingRect(&br)) &&
                            br.Width > 0.0f && br.Height > 0.0f) {
                            double x0 = (double)br.X * scale_x;
                            double y0 = (double)br.Y * scale_y;
                            double x1 = ((double)br.X + (double)br.Width) * scale_x;
                            double y1 = ((double)br.Y + (double)br.Height) * scale_y;
                            if (x0 < min_x) min_x = x0;
                            if (y0 < min_y) min_y = y0;
                            if (x1 > max_x) max_x = x1;
                            if (y1 > max_y) max_y = y1;
                            has_box = true;
                        }
                        word->Release();
                    }
                    words->Release();
                }

                line->Release();

                if (text.empty()) continue;

                FcGuiOcrLine &dst_line = out_ocr->lines[out_ocr->count++];
                std::memset(&dst_line, 0, sizeof(dst_line));
                dst_line.id = out_ocr->count;
                copy_cstr(dst_line.text, sizeof(dst_line.text), text.c_str());
                dst_line.confidence = 1.0;

                if (has_box) {
                    double hx0 = min_x, hy0 = min_y, hx1 = max_x, hy1 = max_y;
                    (void)fc_gui_transform_to_host(&frame->transform, FC_GUI_SPACE_IMAGE,
                                                   min_x, min_y, &hx0, &hy0);
                    (void)fc_gui_transform_to_host(&frame->transform, FC_GUI_SPACE_IMAGE,
                                                   max_x, max_y, &hx1, &hy1);
                    dst_line.bounds.x = std::min(hx0, hx1);
                    dst_line.bounds.y = std::min(hy0, hy1);
                    dst_line.bounds.w = std::max(0.0, std::fabs(hx1 - hx0));
                    dst_line.bounds.h = std::max(0.0, std::fabs(hy1 - hy0));
                }
            }

            inner_st = FC_GUI_OK;
        } while (false);

        safe_release(lines);
        safe_release(res);
        safe_release(op);
        if (handler) handler->Release();
        if (sb) {
            /* Only Close() SoftwareBitmap synchronously once RecognizeAsync has finished;
             * on timeout, just Release() so WinRT keeps it valid until async cancel completes. */
            if (!timed_out) {
                ABI::Windows::Foundation::IClosable *closable = nullptr;
                if (SUCCEEDED(sb->QueryInterface(__uuidof(ABI::Windows::Foundation::IClosable),
                                                 reinterpret_cast<void **>(&closable))) && closable) {
                    (void)closable->Close();
                    closable->Release();
                }
            }
            safe_release(sb);
        }
        safe_release(sb_stat);
        safe_release(bba);
        safe_release(ibuf);
        safe_release(buf_fac);
        safe_release(engine);
        safe_release(ocr_stat);
        return inner_st;
    });

    out_ocr->elapsed_ms = (uint32_t)(monotonic_ms() - start_ms);
    if (st != FC_GUI_OK) {
        std::free(out_ocr->lines);
        out_ocr->lines = nullptr;
        out_ocr->count = 0u;
        out_ocr->capacity = 0u;
        if (st == FC_GUI_ERR_UNSUPPORTED) {
            copy_cstr(out_ocr->engine, sizeof(out_ocr->engine), "none");
        }
    }
    return st;
}

FcGuiStatus fc_gui_platform_ax_snapshot(const FcGuiAxQuery *query, FcGuiAxTree *out_tree) {
    if (!query || !out_tree) return FC_GUI_ERR_INVALID;
    ensure_gui_init();
    std::memset(out_tree, 0, sizeof(*out_tree));

    uint64_t start_ms = monotonic_ms();
    HWND target_hwnd = nullptr;
    if (query->window_id != 0u) {
        target_hwnd = u32_to_hwnd(query->window_id);
        if (!IsWindow(target_hwnd)) {
            return FC_GUI_ERR_NOT_FOUND;
        }
    } else if (query->pid > 0) {
        FindPidWindowCtx fctx{};
        fctx.pid = (DWORD)query->pid;
        fctx.fg_hwnd = GetForegroundWindow();
        (void)EnumWindows(find_window_by_pid_cb, reinterpret_cast<LPARAM>(&fctx));
        target_hwnd = fctx.best_hwnd;
        if (!target_hwnd || !IsWindow(target_hwnd)) {
            return FC_GUI_ERR_NOT_FOUND;
        }
    } else {
        target_hwnd = GetForegroundWindow();
        if (!target_hwnd || !IsWindow(target_hwnd)) {
            (void)EnumWindows(find_first_app_window_cb, reinterpret_cast<LPARAM>(&target_hwnd));
        }
        if (!target_hwnd || !IsWindow(target_hwnd)) {
            target_hwnd = GetShellWindow();
        }
        if (!target_hwnd || !IsWindow(target_hwnd)) {
            target_hwnd = FindWindowW(L"Shell_TrayWnd", nullptr);
        }
        if (!target_hwnd || !IsWindow(target_hwnd)) {
            target_hwnd = GetDesktopWindow();
        }
        if (!target_hwnd || !IsWindow(target_hwnd)) {
            return FC_GUI_ERR_NOT_FOUND;
        }
    }

    DWORD target_pid = 0u;
    (void)GetWindowThreadProcessId(target_hwnd, &target_pid);
    std::string app_name, exe_name;
    query_process_names(target_pid, app_name, exe_name);
    if (app_name.empty()) app_name = "Window";

    RECT wr{};
    if (get_hwnd_extended_rect(target_hwnd, &wr) && (wr.right - wr.left) > 0 && (wr.bottom - wr.top) > 0) {
        out_tree->window_bounds = rect_to_gui_rect(wr);
    } else {
        out_tree->window_bounds = rect_to_gui_rect(get_virtual_desktop_rect());
    }
    out_tree->captured_at_ms = (uint64_t)unix_time_ms();
    out_tree->window_id = hwnd_to_u32(target_hwnd);
    out_tree->pid = (int32_t)target_pid;
    copy_cstr(out_tree->app_name, sizeof(out_tree->app_name), app_name.c_str());
    std::string wtitle = get_window_title_utf8(target_hwnd);
    if (wtitle.empty() && (target_hwnd == GetShellWindow() || target_hwnd == GetDesktopWindow())) {
        wtitle = "Desktop";
    }
    copy_cstr(out_tree->window_title, sizeof(out_tree->window_title), wtitle.c_str());

    uint32_t max_depth = query->max_depth ? std::min<uint32_t>(query->max_depth, FC_GUI_MAX_AX_DEPTH)
                                          : FC_GUI_DEFAULT_AX_DEPTH;
    uint32_t max_nodes = query->max_nodes ? std::min<uint32_t>(query->max_nodes, FC_GUI_MAX_AX_NODES)
                                          : FC_GUI_DEFAULT_AX_NODES;
    uint32_t budget_ms = query->budget_ms ? std::min<uint32_t>(query->budget_ms, FC_GUI_MAX_AX_BUDGET_MS)
                                          : FC_GUI_DEFAULT_AX_BUDGET_MS;

    out_tree->nodes = reinterpret_cast<FcGuiAxNode *>(std::calloc(max_nodes, sizeof(FcGuiAxNode)));
    if (!out_tree->nodes) {
        return FC_GUI_ERR_NOMEM;
    }
    out_tree->capacity = max_nodes;

    FcGuiStatus st = uia_run([&](IUIAutomation *uia, IUIAutomationTreeWalker *walker) -> FcGuiStatus {
        detect_modals_internal(target_hwnd, &out_tree->modals, uia);

        IUIAutomationCacheRequest *cache_children = create_uia_cache_request(uia, true);
        IUIAutomationCacheRequest *cache_elem = create_uia_cache_request(uia, false);
        if (!cache_children || !cache_elem) {
            safe_release(cache_children);
            safe_release(cache_elem);
            return FC_GUI_ERR_NOMEM;
        }

        IUIAutomationElement *root = nullptr;
        HRESULT hr = uia->ElementFromHandleBuildCache(target_hwnd, cache_children, &root);
        if (FAILED(hr) || !root) {
            safe_release(cache_children);
            safe_release(cache_elem);
            return FC_GUI_ERR_IO;
        }

        /* Activate dormant Chrome/Edge/Electron web accessibility trees once per HWND. */
        int child_count = 0;
        IUIAutomationElementArray *init_children = nullptr;
        if (SUCCEEDED(root->GetCachedChildren(&init_children)) && init_children != nullptr) {
            (void)init_children->get_Length(&child_count);
            init_children->Release();
        }

        if (query->activate_web_ax && !was_hwnd_activated(target_hwnd) &&
            (child_count == 0 || is_chromium_or_electron_app(app_name.c_str()))) {
            send_wm_getobject_wake(target_hwnd);
            mark_hwnd_activated(target_hwnd);
            out_tree->web_ax_activated = true;

            uint64_t deadline = start_ms + budget_ms;
            int retries = (child_count == 0) ? 3 : 1;
            for (int r = 0; r < retries; ++r) {
                if (monotonic_ms() + 30u >= deadline) break;
                Sleep(40u);
                IUIAutomationElement *refreshed = nullptr;
                if (SUCCEEDED(root->BuildUpdatedCache(cache_children, &refreshed)) && refreshed != nullptr) {
                    root->Release();
                    root = refreshed;
                    IUIAutomationElementArray *rc_arr = nullptr;
                    if (SUCCEEDED(root->GetCachedChildren(&rc_arr)) && rc_arr != nullptr) {
                        (void)rc_arr->get_Length(&child_count);
                        rc_arr->Release();
                    }
                    if (child_count > 0) break;
                }
            }
        }

        AxWalkCtx wctx{};
        wctx.uia = uia;
        wctx.walker = walker;
        wctx.cache_children = cache_children;
        wctx.cache_elem = cache_elem;
        wctx.query = query;
        wctx.tree = out_tree;
        wctx.target_hwnd = target_hwnd;
        wctx.target_pid = target_pid;
        wctx.app_name = app_name;
        wctx.max_depth = max_depth;
        wctx.max_nodes = max_nodes;
        wctx.deadline_ms = start_ms + budget_ms;
        wctx.next_som_id = 1u;
        wctx.has_explicit_filter = (query->filter_role != FC_ROLE_UNKNOWN) ||
                                   (query->name_contains[0] != '\0') ||
                                   (query->identifier[0] != '\0');

        walk_uia_node(wctx, root, -1, 0u, 0u, true);

        safe_release(root);
        safe_release(cache_children);
        safe_release(cache_elem);
        return FC_GUI_OK;
    });

    out_tree->elapsed_ms = (uint32_t)(monotonic_ms() - start_ms);
    if (st != FC_GUI_OK) {
        for (uint32_t i = 0u; i < out_tree->count; ++i) {
            fc_gui_platform_ax_release_ref(out_tree->nodes[i].platform_ref);
            out_tree->nodes[i].platform_ref = nullptr;
        }
        std::free(out_tree->nodes);
        out_tree->nodes = nullptr;
        out_tree->count = 0u;
        out_tree->capacity = 0u;
    }
    return st;
}

FcGuiStatus fc_gui_platform_ax_at_point(double host_x,
                                        double host_y,
                                        FcGuiAxNode *out_node,
                                        uint32_t *out_window_id) {
    if (!out_node) return FC_GUI_ERR_INVALID;
    ensure_gui_init();
    std::memset(out_node, 0, sizeof(*out_node));
    out_node->parent_idx = -1;
    if (out_window_id) *out_window_id = 0u;

    POINT pt{};
    pt.x = (LONG)std::llround(host_x);
    pt.y = (LONG)std::llround(host_y);

    HWND top_hwnd = WindowFromPoint(pt);
    if (top_hwnd != nullptr) {
        HWND root_hwnd = GetAncestor(top_hwnd, GA_ROOT);
        if (root_hwnd != nullptr) top_hwnd = root_hwnd;
    }
    if (out_window_id) *out_window_id = hwnd_to_u32(top_hwnd);

    DWORD pid = 0u;
    if (top_hwnd != nullptr) {
        (void)GetWindowThreadProcessId(top_hwnd, &pid);
    }
    std::string app_name, exe_name;
    query_process_names(pid, app_name, exe_name);

    return uia_run([&](IUIAutomation *uia, IUIAutomationTreeWalker * /*walker*/) -> FcGuiStatus {
        IUIAutomationCacheRequest *creq = create_uia_cache_request(uia, false);
        if (!creq) return FC_GUI_ERR_NOMEM;

        IUIAutomationElement *el = nullptr;
        HRESULT hr = uia->ElementFromPointBuildCache(pt, creq, &el);
        creq->Release();
        if (FAILED(hr) || !el) {
            return FC_GUI_ERR_NOT_FOUND;
        }

        CONTROLTYPEID ct = 0;
        populate_node_from_cached(el, app_name.c_str(), out_node, &ct);
        out_node->platform_ref = nullptr;

        if (out_window_id && *out_window_id == 0u) {
            UIA_HWND u_hwnd = nullptr;
            if (SUCCEEDED(el->get_CurrentNativeWindowHandle(&u_hwnd)) && u_hwnd != nullptr) {
                HWND h = reinterpret_cast<HWND>(u_hwnd);
                HWND r = GetAncestor(h, GA_ROOT);
                *out_window_id = hwnd_to_u32(r ? r : h);
            }
        }

        el->Release();
        return FC_GUI_OK;
    });
}

void fc_gui_platform_ax_release_ref(void *platform_ref) {
    if (platform_ref != nullptr) {
        delete reinterpret_cast<WinUiaRef *>(platform_ref);
    }
}

FcGuiStatus fc_gui_platform_ax_validate_ref(const FcGuiAxNode *node,
                                            FcGuiRect *out_live_bounds,
                                            uint32_t *out_live_states) {
    if (!node || !node->platform_ref) return FC_GUI_ERR_STALE_REF;
    ensure_gui_init();

    return uia_run([&](IUIAutomation *uia, IUIAutomationTreeWalker *walker) -> FcGuiStatus {
        IUIAutomationElement *el = resolve_uia_element_by_ref(uia, walker, node);
        if (!el) return FC_GUI_ERR_STALE_REF;

        IUIAutomationCacheRequest *creq = create_uia_cache_request(uia, false);
        IUIAutomationElement *cached = nullptr;
        if (creq != nullptr) {
            (void)el->BuildUpdatedCache(creq, &cached);
            creq->Release();
        }
        el->Release();
        if (!cached) return FC_GUI_ERR_STALE_REF;

        const auto *ref = reinterpret_cast<const WinUiaRef *>(node->platform_ref);
        std::string app_name, exe_name;
        query_process_names(ref->pid, app_name, exe_name);

        FcGuiAxNode fresh{};
        CONTROLTYPEID ct = 0;
        populate_node_from_cached(cached, app_name.c_str(), &fresh, &ct);
        cached->Release();

        if (out_live_bounds) *out_live_bounds = fresh.bounds;
        if (out_live_states) *out_live_states = fresh.states;
        return FC_GUI_OK;
    });
}

FcGuiStatus fc_gui_platform_ax_perform(const FcGuiAxNode *node,
                                       const char *action_name,
                                       const char *opt_value_utf8,
                                       size_t opt_value_len,
                                       char method_used[32]) {
    if (!node || !node->platform_ref || !action_name || !action_name[0]) {
        return FC_GUI_ERR_INVALID;
    }
    if (method_used) method_used[0] = '\0';
    ensure_gui_init();

    return uia_run([&](IUIAutomation *uia, IUIAutomationTreeWalker *walker) -> FcGuiStatus {
        IUIAutomationElement *el = resolve_uia_element_by_ref(uia, walker, node);
        if (!el) return FC_GUI_ERR_STALE_REF;

        BOOL enabled = TRUE;
        if (SUCCEEDED(el->get_CurrentIsEnabled(&enabled)) && enabled == FALSE) {
            el->Release();
            return FC_GUI_ERR_NOT_ACTIONABLE;
        }

        FcGuiStatus st = FC_GUI_ERR_NOT_ACTIONABLE;

        if (equals_ci(action_name, "press") || equals_ci(action_name, "click") ||
            equals_ci(action_name, "invoke")) {
            IUIAutomationInvokePattern *inv = nullptr;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_InvokePatternId,
                                                  __uuidof(IUIAutomationInvokePattern),
                                                  reinterpret_cast<void **>(&inv))) &&
                inv != nullptr) {
                if (SUCCEEDED(inv->Invoke())) {
                    if (method_used) copy_cstr(method_used, 32u, "uia_invoke");
                    st = FC_GUI_OK;
                }
                inv->Release();
            }
            if (st != FC_GUI_OK) {
                IUIAutomationTogglePattern *tog = nullptr;
                if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TogglePatternId,
                                                      __uuidof(IUIAutomationTogglePattern),
                                                      reinterpret_cast<void **>(&tog))) &&
                    tog != nullptr) {
                    if (SUCCEEDED(tog->Toggle())) {
                        if (method_used) copy_cstr(method_used, 32u, "uia_toggle");
                        st = FC_GUI_OK;
                    }
                    tog->Release();
                }
            }
            if (st != FC_GUI_OK) {
                IUIAutomationSelectionItemPattern *sel = nullptr;
                if (SUCCEEDED(el->GetCurrentPatternAs(UIA_SelectionItemPatternId,
                                                      __uuidof(IUIAutomationSelectionItemPattern),
                                                      reinterpret_cast<void **>(&sel))) &&
                    sel != nullptr) {
                    if (SUCCEEDED(sel->Select())) {
                        if (method_used) copy_cstr(method_used, 32u, "uia_select");
                        st = FC_GUI_OK;
                    }
                    sel->Release();
                }
            }
            if (st != FC_GUI_OK) {
                IUIAutomationExpandCollapsePattern *ec = nullptr;
                if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ExpandCollapsePatternId,
                                                      __uuidof(IUIAutomationExpandCollapsePattern),
                                                      reinterpret_cast<void **>(&ec))) &&
                    ec != nullptr) {
                    ExpandCollapseState ecs = ExpandCollapseState_Collapsed;
                    (void)ec->get_CurrentExpandCollapseState(&ecs);
                    HRESULT ehr = (ecs == ExpandCollapseState_Expanded) ? ec->Collapse() : ec->Expand();
                    if (SUCCEEDED(ehr)) {
                        if (method_used) copy_cstr(method_used, 32u, "uia_expand");
                        st = FC_GUI_OK;
                    }
                    ec->Release();
                }
            }
        } else if (equals_ci(action_name, "toggle")) {
            IUIAutomationTogglePattern *tog = nullptr;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_TogglePatternId,
                                                  __uuidof(IUIAutomationTogglePattern),
                                                  reinterpret_cast<void **>(&tog))) &&
                tog != nullptr) {
                if (SUCCEEDED(tog->Toggle())) {
                    if (method_used) copy_cstr(method_used, 32u, "uia_toggle");
                    st = FC_GUI_OK;
                }
                tog->Release();
            }
        } else if (equals_ci(action_name, "select")) {
            IUIAutomationSelectionItemPattern *sel = nullptr;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_SelectionItemPatternId,
                                                  __uuidof(IUIAutomationSelectionItemPattern),
                                                  reinterpret_cast<void **>(&sel))) &&
                sel != nullptr) {
                if (SUCCEEDED(sel->Select())) {
                    if (method_used) copy_cstr(method_used, 32u, "uia_select");
                    st = FC_GUI_OK;
                }
                sel->Release();
            }
        } else if (equals_ci(action_name, "expand") || equals_ci(action_name, "show_menu")) {
            IUIAutomationExpandCollapsePattern *ec = nullptr;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ExpandCollapsePatternId,
                                                  __uuidof(IUIAutomationExpandCollapsePattern),
                                                  reinterpret_cast<void **>(&ec))) &&
                ec != nullptr) {
                if (SUCCEEDED(ec->Expand())) {
                    if (method_used) copy_cstr(method_used, 32u, "uia_expand");
                    st = FC_GUI_OK;
                }
                ec->Release();
            }
        } else if (equals_ci(action_name, "collapse")) {
            IUIAutomationExpandCollapsePattern *ec = nullptr;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ExpandCollapsePatternId,
                                                  __uuidof(IUIAutomationExpandCollapsePattern),
                                                  reinterpret_cast<void **>(&ec))) &&
                ec != nullptr) {
                if (SUCCEEDED(ec->Collapse())) {
                    if (method_used) copy_cstr(method_used, 32u, "uia_collapse");
                    st = FC_GUI_OK;
                }
                ec->Release();
            }
        } else if (equals_ci(action_name, "focus")) {
            if (SUCCEEDED(el->SetFocus())) {
                if (method_used) copy_cstr(method_used, 32u, "uia_focus");
                st = FC_GUI_OK;
            }
        } else if (equals_ci(action_name, "set_value")) {
            IUIAutomationValuePattern *vp = nullptr;
            if (SUCCEEDED(el->GetCurrentPatternAs(UIA_ValuePatternId,
                                                  __uuidof(IUIAutomationValuePattern),
                                                  reinterpret_cast<void **>(&vp))) &&
                vp != nullptr) {
                BOOL readonly = FALSE;
                (void)vp->get_CurrentIsReadOnly(&readonly);
                if (readonly == FALSE) {
                    std::wstring wval = (opt_value_utf8 && opt_value_len > 0u)
                                            ? utf8_to_wide(opt_value_utf8, opt_value_len)
                                            : std::wstring();
                    BSTR bval = SysAllocStringLen(wval.c_str(), (UINT)wval.size());
                    if (bval != nullptr) {
                        if (SUCCEEDED(vp->SetValue(bval))) {
                            if (method_used) copy_cstr(method_used, 32u, "uia_set_value");
                            st = FC_GUI_OK;
                        }
                        if (!wval.empty()) {
                            SecureZeroMemory(bval, wval.size() * sizeof(wchar_t));
                            SecureZeroMemory(wval.data(), wval.size() * sizeof(wchar_t));
                        }
                        SysFreeString(bval);
                    }
                }
                vp->Release();
            }
        }

        el->Release();
        return st;
    });
}

FcGuiStatus fc_gui_platform_focus_window(uint32_t window_id, bool raise_window) {
    if (window_id == 0u) return FC_GUI_ERR_INVALID;
    ensure_gui_init();
    HWND hwnd = u32_to_hwnd(window_id);
    if (!IsWindow(hwnd)) return FC_GUI_ERR_NOT_FOUND;
    if (!raise_window) return FC_GUI_OK;
    return md_to_gui_status(md_win_focus_window(window_id));
}

FcGuiStatus fc_gui_platform_mouse_move(double host_x, double host_y) {
    ensure_gui_init();
    int ix = (int)std::llround(host_x);
    int iy = (int)std::llround(host_y);

    /* Do NOT call SetCursorPos before SendInput so win32k generates WM_POINTERUPDATE for XAML drags. */
    LONG ax = 0, ay = 0;
    host_px_to_vdesk_abs((double)ix, (double)iy, &ax, &ay);
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = ax;
    in.mi.dy = ay;
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE |
                    MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MOVE_NOCOALESCE;
    return (SendInput(1u, &in, sizeof(INPUT)) == 1u) ? FC_GUI_OK : FC_GUI_ERR_IO;
}

FcGuiStatus fc_gui_platform_mouse_button(double host_x,
                                         double host_y,
                                         uint8_t button,
                                         bool is_down,
                                         uint8_t click_count,
                                         uint8_t modifiers) {
    (void)click_count; /* Windows detects double/triple clicks from rapid down/up timing. */
    ensure_gui_init();

    uint8_t btn = (button == MD_BTN_NONE) ? (uint8_t)MD_BTN_LEFT : button;
    uint8_t md_mods = map_gui_modifiers_to_md(modifiers);
    int ix = (int)std::llround(host_x);
    int iy = (int)std::llround(host_y);

    LONG ax = 0, ay = 0;
    host_px_to_vdesk_abs((double)ix, (double)iy, &ax, &ay);

    EnterCriticalSection(&g_gui_input_cs);

    if (is_down && md_mods != 0u) {
        uint8_t to_press = (uint8_t)(md_mods & ~g_gui_held_mods);
        if (to_press != 0u) {
            send_modifier_mask(to_press, true);
            g_gui_held_mods |= to_press;
        }
    }

    INPUT ins[2]{};
    ins[0].type = INPUT_MOUSE;
    ins[0].mi.dx = ax;
    ins[0].mi.dy = ay;
    ins[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE |
                        MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MOVE_NOCOALESCE;

    ins[1].type = INPUT_MOUSE;
    if (is_down) {
        g_gui_held_buttons |= btn_to_mask(btn);
        if (btn == MD_BTN_RIGHT) ins[1].mi.dwFlags = MOUSEEVENTF_RIGHTDOWN;
        else if (btn == MD_BTN_MIDDLE) ins[1].mi.dwFlags = MOUSEEVENTF_MIDDLEDOWN;
        else ins[1].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    } else {
        g_gui_held_buttons &= (uint8_t)~btn_to_mask(btn);
        if (btn == MD_BTN_RIGHT) ins[1].mi.dwFlags = MOUSEEVENTF_RIGHTUP;
        else if (btn == MD_BTN_MIDDLE) ins[1].mi.dwFlags = MOUSEEVENTF_MIDDLEUP;
        else ins[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    }

    UINT sent = SendInput(2u, ins, sizeof(INPUT));

    if (!is_down && g_gui_held_mods != 0u) {
        send_modifier_mask(g_gui_held_mods, false);
        g_gui_held_mods = 0u;
    }

    LeaveCriticalSection(&g_gui_input_cs);
    return (sent == 2u) ? FC_GUI_OK : FC_GUI_ERR_IO;
}

FcGuiStatus fc_gui_platform_mouse_drag(double from_x,
                                       double from_y,
                                       double to_x,
                                       double to_y,
                                       uint8_t button,
                                       uint32_t duration_ms,
                                       uint8_t modifiers) {
    ensure_gui_init();
    uint8_t btn = (button == MD_BTN_NONE) ? (uint8_t)MD_BTN_LEFT : button;
    uint32_t dur = (duration_ms == 0u) ? 200u : std::min<uint32_t>(duration_ms, 5000u);
    uint32_t steps = std::max<uint32_t>(4u, std::min<uint32_t>(60u, dur / 12u));
    uint32_t step_sleep = std::max<uint32_t>(1u, dur / steps);

    FcGuiStatus st = fc_gui_platform_mouse_move(from_x, from_y);
    if (st != FC_GUI_OK) return st;
    Sleep(10u);

    st = fc_gui_platform_mouse_button(from_x, from_y, btn, true, 1u, modifiers);
    if (st != FC_GUI_OK) return st;

    for (uint32_t i = 1u; i <= steps; ++i) {
        double t = (double)i / (double)steps;
        double cx = from_x + (to_x - from_x) * t;
        double cy = from_y + (to_y - from_y) * t;
        (void)fc_gui_platform_mouse_move(cx, cy);
        Sleep(step_sleep);
    }

    return fc_gui_platform_mouse_button(to_x, to_y, btn, false, 1u, modifiers);
}

FcGuiStatus fc_gui_platform_scroll(double host_x,
                                   double host_y,
                                   bool has_point,
                                   int32_t dx_px,
                                   int32_t dy_px,
                                   uint8_t modifiers) {
    ensure_gui_init();
    if (has_point) {
        FcGuiStatus mst = fc_gui_platform_mouse_move(host_x, host_y);
        if (mst != FC_GUI_OK) return mst;
    }

    uint8_t md_mods = map_gui_modifiers_to_md(modifiers);
    if (md_mods != 0u) {
        send_modifier_mask(md_mods, true);
    }

    MdScrollEvent ev{};
    ev.dx_px = dx_px;
    ev.dy_px = dy_px;
    ev.modifiers = md_mods;
    ev.phase = 0u;
    MdStatus st = md_win_inject_scroll(&ev);

    if (md_mods != 0u) {
        send_modifier_mask(md_mods, false);
    }
    return md_to_gui_status(st);
}

FcGuiStatus fc_gui_platform_key_combo(uint16_t mac_keycode, uint8_t modifiers) {
    ensure_gui_init();
    uint8_t md_mods = map_gui_modifiers_to_md(modifiers);

    MdKeyEvent down_ev{};
    down_ev.mac_keycode = mac_keycode;
    down_ev.is_down = 1u;
    down_ev.modifiers = md_mods;

    MdStatus st = md_win_inject_key(&down_ev);
    if (st == MD_ERR_UNSUPPORTED) {
        WORD vk = 0u;
        bool ext = false;
        if (!map_extra_mac_keycode_to_win(mac_keycode, &vk, &ext)) {
            return FC_GUI_ERR_UNSUPPORTED;
        }
        if (md_mods != 0u) send_modifier_mask(md_mods, true);
        send_raw_vk(vk, ext, true);
        send_raw_vk(vk, ext, false);
        if (md_mods != 0u) send_modifier_mask(md_mods, false);
        return FC_GUI_OK;
    }
    if (st != MD_OK) {
        return md_to_gui_status(st);
    }

    MdKeyEvent up_ev{};
    up_ev.mac_keycode = mac_keycode;
    up_ev.is_down = 0u;
    up_ev.modifiers = 0u;
    return md_to_gui_status(md_win_inject_key(&up_ev));
}

FcGuiStatus fc_gui_platform_type_text(const char *utf8,
                                      size_t len,
                                      FcGuiTextMethod method,
                                      bool sensitive,
                                      char method_used[32]) {
    if (!utf8) return FC_GUI_ERR_INVALID;
    if (method_used) method_used[0] = '\0';
    if (len == 0u) {
        if (method_used) copy_cstr(method_used, 32u, "noop");
        return FC_GUI_OK;
    }
    ensure_gui_init();

    bool use_paste = false;
    if (method == FC_TEXT_PASTE) {
        use_paste = true;
    } else if (method == FC_TEXT_KEYSTROKES || method == FC_TEXT_AX_VALUE) {
        use_paste = false;
    } else {
        /* FC_TEXT_AUTO: keep short sensitive text off clipboard; paste long/multiline/Unicode. */
        bool has_nl_or_non_ascii = false;
        for (size_t i = 0u; i < len; ++i) {
            unsigned char c = (unsigned char)utf8[i];
            if (c == '\n' || c == '\r' || c >= 0x80u) {
                has_nl_or_non_ascii = true;
                break;
            }
        }
        if (sensitive && len <= 512u) {
            use_paste = false;
        } else {
            use_paste = (len > 24u) || has_nl_or_non_ascii;
        }
    }

    if (use_paste) {
        MdStatus st = md_win_paste_text_preserve_clipboard(utf8, len);
        if (st == MD_OK) {
            if (method_used) copy_cstr(method_used, 32u, "paste");
            return FC_GUI_OK;
        }
        /* Fall back to direct Unicode SendInput if clipboard is locked by another app. */
    }

    MdStatus st = md_win_inject_text(utf8, len);
    if (st == MD_OK && method_used) {
        copy_cstr(method_used, 32u, "keystrokes");
    }
    return md_to_gui_status(st);
}

FcGuiStatus fc_gui_platform_clipboard_get(char **out_utf8, size_t *out_len) {
    if (!out_utf8 || !out_len) return FC_GUI_ERR_INVALID;
    ensure_gui_init();
    *out_utf8 = nullptr;
    *out_len = 0u;

    size_t cap = 64u * 1024u;
    const size_t max_cap = 4u * 1024u * 1024u;
    for (;;) {
        char *buf = reinterpret_cast<char *>(std::malloc(cap));
        if (!buf) return FC_GUI_ERR_NOMEM;
        size_t got = 0u;
        MdStatus st = md_win_get_clipboard_text(buf, cap, &got);
        if (st == MD_OK) {
            *out_utf8 = buf;
            *out_len = got;
            return FC_GUI_OK;
        }
        std::free(buf);
        if (st == MD_ERR_BUFFER_TOO_SMALL && cap < max_cap) {
            cap = std::min<size_t>(cap * 2u, max_cap);
            continue;
        }
        return md_to_gui_status(st);
    }
}

FcGuiStatus fc_gui_platform_clipboard_set(const char *utf8, size_t len) {
    if (!utf8) return FC_GUI_ERR_INVALID;
    ensure_gui_init();
    return md_to_gui_status(md_win_set_clipboard_text(utf8, len));
}

void fc_gui_platform_wake_display(void) {
    ensure_gui_init();
    md_win_wake_display();
}

void fc_gui_platform_release_held_inputs(void) {
    ensure_gui_init();
    EnterCriticalSection(&g_gui_input_cs);
    if (g_gui_held_buttons != 0u) {
        if ((g_gui_held_buttons & btn_to_mask(MD_BTN_LEFT)) != 0u) {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_LEFTUP;
            (void)SendInput(1u, &in, sizeof(INPUT));
        }
        if ((g_gui_held_buttons & btn_to_mask(MD_BTN_RIGHT)) != 0u) {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_RIGHTUP;
            (void)SendInput(1u, &in, sizeof(INPUT));
        }
        if ((g_gui_held_buttons & btn_to_mask(MD_BTN_MIDDLE)) != 0u) {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_MIDDLEUP;
            (void)SendInput(1u, &in, sizeof(INPUT));
        }
        g_gui_held_buttons = 0u;
    }
    if (g_gui_held_mods != 0u) {
        send_modifier_mask(g_gui_held_mods, false);
        g_gui_held_mods = 0u;
    }
    LeaveCriticalSection(&g_gui_input_cs);
    md_win_release_held_inputs();
}

void fc_gui_platform_shutdown(void) {
    if (InterlockedCompareExchange(&g_gui_initialized, 0, 0) == 0) {
        return;
    }

    EnterCriticalSection(&g_uia_cs);
    g_uia_shutting_down = true;
    WakeAllConditionVariable(&g_uia_cv);
    HANDLE h = g_uia_thread;
    g_uia_thread = nullptr;
    LeaveCriticalSection(&g_uia_cs);

    if (h != nullptr) {
        DWORD wr = WaitForSingleObject(h, kUiaShutdownWaitMs);
        CloseHandle(h);
        if (wr == WAIT_OBJECT_0) {
            EnterCriticalSection(&g_uia_cs);
            g_uia_running = false;
            g_uia_shutting_down = false;
            g_activated_web_hwnds.clear();
            LeaveCriticalSection(&g_uia_cs);
        }
    } else {
        EnterCriticalSection(&g_uia_cs);
        g_uia_shutting_down = false;
        g_activated_web_hwnds.clear();
        LeaveCriticalSection(&g_uia_cs);
    }
}

} /* extern "C" */
