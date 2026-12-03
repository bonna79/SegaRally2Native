// macOS/Linux port: the Win32 functions declared in src/platform/compat/*.h,
// with POSIX, the C++ standard library and SDL3. Fonts and text (GDI) are in
// ui_draw_stb.cpp, next to the rasteriser that uses them.
#include <windows.h>
#include <mmsystem.h>
#include <dwmapi.h>

#include <SDL3/SDL.h>

#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <climits>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <crt_externs.h>     // _NSGetArgv, _NSGetEnviron
#include <mach-o/dyld.h>     // _NSGetExecutablePath
#endif

extern char** environ;

namespace {

// Every HANDLE made here (not the standard ones): CloseHandle deletes it
struct Handle {
    virtual ~Handle() = default;
};

struct StdHandle {
    int fd;
};
StdHandle g_std[3] = {{0}, {1}, {2}};
bool is_std(HANDLE h) { return h == &g_std[0] || h == &g_std[1] || h == &g_std[2]; }

thread_local DWORD t_last_error = 0;
void set_error_from_errno() {
    switch (errno) {
    case ENOENT: t_last_error = ERROR_FILE_NOT_FOUND; break;
    case ENOTDIR: t_last_error = ERROR_PATH_NOT_FOUND; break;
    case EACCES:
    case EPERM: t_last_error = ERROR_ACCESS_DENIED; break;
    case EEXIST: t_last_error = ERROR_ALREADY_EXISTS; break;
    default: t_last_error = DWORD(errno); break;
    }
}

// Windows paths in the game use either separator
std::string posix_path(const char* p) {
    std::string s = p ? p : "";
    for (char& c : s)
        if (c == '\\') c = '/';
    return s;
}

std::string utf8(const wchar_t* w) {
    std::string out;
    for (; w && *w; w++) {
        uint32_t c = uint32_t(*w);
        if (c < 0x80) {
            out += char(c);
        } else if (c < 0x800) {
            out += char(0xC0 | (c >> 6)), out += char(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += char(0xE0 | (c >> 12)), out += char(0x80 | ((c >> 6) & 0x3F)), out += char(0x80 | (c & 0x3F));
        } else {
            out += char(0xF0 | (c >> 18)), out += char(0x80 | ((c >> 12) & 0x3F));
            out += char(0x80 | ((c >> 6) & 0x3F)), out += char(0x80 | (c & 0x3F));
        }
    }
    return out;
}

std::wstring widen(const std::string& s) {
    std::wstring out;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp;
        int n;
        if (c < 0x80) cp = c, n = 1;
        else if ((c >> 5) == 6) cp = c & 0x1F, n = 2;
        else if ((c >> 4) == 14) cp = c & 0x0F, n = 3;
        else cp = c & 0x07, n = 4;
        for (int k = 1; k < n && i + size_t(k) < s.size(); k++) cp = (cp << 6) | ((unsigned char)s[i + size_t(k)] & 0x3F);
        out += wchar_t(cp);
        i += size_t(n);
    }
    return out;
}

std::string exe_path() {
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string p(size, '\0');
    if (_NSGetExecutablePath(p.data(), &size) != 0) return "";
    p.resize(strlen(p.c_str()));
    char real[PATH_MAX];
    return realpath(p.c_str(), real) ? std::string(real) : p;
#else
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    return n > 0 ? std::string(buf, size_t(n)) : std::string();
#endif
}

// This process's own arguments (main() keeps them to itself)
std::vector<std::string> own_args() {
    std::vector<std::string> args;
#if defined(__APPLE__)
    int argc = *_NSGetArgc();
    char** argv = *_NSGetArgv();
    for (int i = 0; i < argc; i++) args.emplace_back(argv[i]);
#else
    if (FILE* f = fopen("/proc/self/cmdline", "rb")) {
        std::string cur;
        for (int c; (c = fgetc(f)) != EOF;) {
            if (c == 0) args.push_back(cur), cur.clear();
            else cur += char(c);
        }
        fclose(f);
    }
#endif
    return args;
}

SDL_Window* sdl(HWND h) { return reinterpret_cast<SDL_Window*>(h); }

}  // namespace

// ---- Keyboard: Windows virtual keys <-> SDL scancodes -----------------------
// (by position on a US keyboard, as Windows names the VK_OEM_* keys)
namespace {
struct VkScan {
    int vk;
    SDL_Scancode sc;
};
const VkScan kVkScan[] = {
    {VK_BACK, SDL_SCANCODE_BACKSPACE}, {VK_TAB, SDL_SCANCODE_TAB}, {VK_RETURN, SDL_SCANCODE_RETURN},
    {VK_PAUSE, SDL_SCANCODE_PAUSE}, {VK_CAPITAL, SDL_SCANCODE_CAPSLOCK}, {VK_ESCAPE, SDL_SCANCODE_ESCAPE},
    {VK_SPACE, SDL_SCANCODE_SPACE}, {VK_PRIOR, SDL_SCANCODE_PAGEUP}, {VK_NEXT, SDL_SCANCODE_PAGEDOWN},
    {VK_END, SDL_SCANCODE_END}, {VK_HOME, SDL_SCANCODE_HOME}, {VK_LEFT, SDL_SCANCODE_LEFT}, {VK_UP, SDL_SCANCODE_UP},
    {VK_RIGHT, SDL_SCANCODE_RIGHT}, {VK_DOWN, SDL_SCANCODE_DOWN}, {VK_SNAPSHOT, SDL_SCANCODE_PRINTSCREEN},
    {VK_INSERT, SDL_SCANCODE_INSERT}, {VK_DELETE, SDL_SCANCODE_DELETE}, {VK_LWIN, SDL_SCANCODE_LGUI},
    {VK_RWIN, SDL_SCANCODE_RGUI}, {VK_APPS, SDL_SCANCODE_APPLICATION},
    {VK_NUMPAD0, SDL_SCANCODE_KP_0}, {VK_NUMPAD1, SDL_SCANCODE_KP_1}, {VK_NUMPAD2, SDL_SCANCODE_KP_2},
    {VK_NUMPAD3, SDL_SCANCODE_KP_3}, {VK_NUMPAD4, SDL_SCANCODE_KP_4}, {VK_NUMPAD5, SDL_SCANCODE_KP_5},
    {VK_NUMPAD6, SDL_SCANCODE_KP_6}, {VK_NUMPAD7, SDL_SCANCODE_KP_7}, {VK_NUMPAD8, SDL_SCANCODE_KP_8},
    {VK_NUMPAD9, SDL_SCANCODE_KP_9}, {VK_MULTIPLY, SDL_SCANCODE_KP_MULTIPLY}, {VK_ADD, SDL_SCANCODE_KP_PLUS},
    {VK_SUBTRACT, SDL_SCANCODE_KP_MINUS}, {VK_DECIMAL, SDL_SCANCODE_KP_PERIOD}, {VK_DIVIDE, SDL_SCANCODE_KP_DIVIDE},
    {VK_F1, SDL_SCANCODE_F1}, {VK_F2, SDL_SCANCODE_F2}, {VK_F3, SDL_SCANCODE_F3}, {VK_F4, SDL_SCANCODE_F4},
    {VK_F5, SDL_SCANCODE_F5}, {VK_F6, SDL_SCANCODE_F6}, {VK_F7, SDL_SCANCODE_F7}, {VK_F8, SDL_SCANCODE_F8},
    {VK_F9, SDL_SCANCODE_F9}, {VK_F10, SDL_SCANCODE_F10}, {VK_F11, SDL_SCANCODE_F11}, {VK_F12, SDL_SCANCODE_F12},
    {VK_F13, SDL_SCANCODE_F13}, {VK_F14, SDL_SCANCODE_F14}, {VK_F15, SDL_SCANCODE_F15}, {VK_F16, SDL_SCANCODE_F16},
    {VK_F17, SDL_SCANCODE_F17}, {VK_F18, SDL_SCANCODE_F18}, {VK_F19, SDL_SCANCODE_F19}, {VK_F20, SDL_SCANCODE_F20},
    {VK_F21, SDL_SCANCODE_F21}, {VK_F22, SDL_SCANCODE_F22}, {VK_F23, SDL_SCANCODE_F23}, {VK_F24, SDL_SCANCODE_F24},
    {VK_NUMLOCK, SDL_SCANCODE_NUMLOCKCLEAR}, {VK_SCROLL, SDL_SCANCODE_SCROLLLOCK},
    {VK_LSHIFT, SDL_SCANCODE_LSHIFT}, {VK_RSHIFT, SDL_SCANCODE_RSHIFT}, {VK_LCONTROL, SDL_SCANCODE_LCTRL},
    {VK_RCONTROL, SDL_SCANCODE_RCTRL}, {VK_LMENU, SDL_SCANCODE_LALT}, {VK_RMENU, SDL_SCANCODE_RALT},
    {VK_OEM_1, SDL_SCANCODE_SEMICOLON}, {VK_OEM_PLUS, SDL_SCANCODE_EQUALS}, {VK_OEM_COMMA, SDL_SCANCODE_COMMA},
    {VK_OEM_MINUS, SDL_SCANCODE_MINUS}, {VK_OEM_PERIOD, SDL_SCANCODE_PERIOD}, {VK_OEM_2, SDL_SCANCODE_SLASH},
    {VK_OEM_3, SDL_SCANCODE_GRAVE}, {VK_OEM_4, SDL_SCANCODE_LEFTBRACKET}, {VK_OEM_5, SDL_SCANCODE_BACKSLASH},
    {VK_OEM_6, SDL_SCANCODE_RIGHTBRACKET}, {VK_OEM_7, SDL_SCANCODE_APOSTROPHE},
    {VK_OEM_102, SDL_SCANCODE_NONUSBACKSLASH},
};
}  // namespace

int sr2_vk_from_scancode(int sc) {
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return 'A' + (sc - SDL_SCANCODE_A);
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return '1' + (sc - SDL_SCANCODE_1);
    if (sc == SDL_SCANCODE_0) return '0';
    if (sc == SDL_SCANCODE_KP_ENTER) return VK_RETURN;
    for (const VkScan& e : kVkScan)
        if (e.sc == sc) return e.vk;
    return 0;
}

int sr2_scancode_from_vk(int vk) {
    if (vk >= 'A' && vk <= 'Z') return SDL_SCANCODE_A + (vk - 'A');
    if (vk >= '1' && vk <= '9') return SDL_SCANCODE_1 + (vk - '1');
    if (vk == '0') return SDL_SCANCODE_0;
    for (const VkScan& e : kVkScan)
        if (e.vk == vk) return e.sc;
    return SDL_SCANCODE_UNKNOWN;
}

SHORT GetAsyncKeyState(int vk) {
    auto held = [](int sc) {
        int n = 0;
        const bool* keys = SDL_GetKeyboardState(&n);
        return keys && sc > 0 && sc < n && keys[sc];
    };
    bool down = false;
    switch (vk) {
    case VK_SHIFT: down = held(SDL_SCANCODE_LSHIFT) || held(SDL_SCANCODE_RSHIFT); break;
    case VK_CONTROL: down = held(SDL_SCANCODE_LCTRL) || held(SDL_SCANCODE_RCTRL); break;
    case VK_MENU: down = held(SDL_SCANCODE_LALT) || held(SDL_SCANCODE_RALT); break;
    case VK_LBUTTON: down = (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_LMASK) != 0; break;
    case VK_RBUTTON: down = (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_RMASK) != 0; break;
    case VK_MBUTTON: down = (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_MMASK) != 0; break;
    case VK_RETURN: down = held(SDL_SCANCODE_RETURN) || held(SDL_SCANCODE_KP_ENTER); break;
    default: down = held(sr2_scancode_from_vk(vk)); break;
    }
    return down ? SHORT(0x8000) : SHORT(0);
}

SHORT GetKeyState(int vk) { return GetAsyncKeyState(vk); }

// The "scan code" here is the SDL scancode (only GetKeyNameTextW reads it back)
UINT MapVirtualKeyA(UINT code, UINT map_type) {
    switch (map_type) {
    case MAPVK_VK_TO_VSC: return UINT(sr2_scancode_from_vk(int(code)));
    case MAPVK_VSC_TO_VK:
    case MAPVK_VSC_TO_VK_EX: return UINT(sr2_vk_from_scancode(int(code)));
    case MAPVK_VK_TO_CHAR: {
        SDL_Keycode k = SDL_GetKeyFromScancode(SDL_Scancode(sr2_scancode_from_vk(int(code))), SDL_KMOD_NONE, false);
        return k < 0x110000 ? UINT(k) : 0;
    }
    }
    return 0;
}
UINT MapVirtualKeyW(UINT code, UINT map_type) { return MapVirtualKeyA(code, map_type); }

// The key's name on the keyboard in use (a Spanish one's Ñ...)
int GetKeyNameTextW(LONG lparam, LPWSTR out, int size) {
    if (!out || size <= 0) return 0;
    SDL_Scancode sc = SDL_Scancode((lparam >> 16) & 0x1FF);
    SDL_Keycode k = SDL_GetKeyFromScancode(sc, SDL_KMOD_NONE, false);
    const char* name = k != SDLK_UNKNOWN ? SDL_GetKeyName(k) : SDL_GetScancodeName(sc);
    std::wstring w = widen(name ? name : "");
    int n = std::min(int(w.size()), size - 1);
    std::copy(w.begin(), w.begin() + n, out);
    out[n] = 0;
    return n;
}

// One character in the low word (the way the game calls it), or a string
LPWSTR CharUpperW(LPWSTR s) {
    if ((uintptr_t(s) >> 16) == 0) return LPWSTR(uintptr_t(std::towupper(wint_t(uintptr_t(s)))));
    for (wchar_t* c = s; *c; c++) *c = wchar_t(std::towupper(wint_t(*c)));
    return s;
}

// ---- Windows and monitors ---------------------------------------------------
int MessageBoxA(HWND hwnd, LPCSTR text, LPCSTR caption, UINT type) {
    fprintf(stderr, "%s: %s\n", caption ? caption : "", text ? text : "");
    SDL_MessageBoxFlags flags = (type & 0xF0) == MB_ICONERROR     ? SDL_MESSAGEBOX_ERROR
                                : (type & 0xF0) == MB_ICONWARNING ? SDL_MESSAGEBOX_WARNING
                                                                  : SDL_MESSAGEBOX_INFORMATION;
    SDL_ShowSimpleMessageBox(flags, caption ? caption : "", text ? text : "", sdl(hwnd));
    return IDOK;
}

BOOL GetClientRect(HWND hwnd, LPRECT rect) {
    int w = 0, h = 0;
    if (!hwnd || !rect || !SDL_GetWindowSizeInPixels(sdl(hwnd), &w, &h)) return FALSE;
    *rect = RECT{0, 0, w, h};
    return TRUE;
}

// Screen coordinates: the window's position (in points) scaled to pixels
static bool window_origin(HWND hwnd, int& x, int& y) {
    if (!hwnd || !SDL_GetWindowPosition(sdl(hwnd), &x, &y)) return false;
    float d = SDL_GetWindowPixelDensity(sdl(hwnd));
    x = int(float(x) * d), y = int(float(y) * d);
    return true;
}

BOOL GetWindowRect(HWND hwnd, LPRECT rect) {
    int x, y;
    RECT c;
    if (!rect || !window_origin(hwnd, x, y) || !GetClientRect(hwnd, &c)) return FALSE;
    *rect = RECT{x, y, x + c.right, y + c.bottom};
    return TRUE;
}

BOOL ClientToScreen(HWND hwnd, LPPOINT p) {
    int x, y;
    if (!p || !window_origin(hwnd, x, y)) return FALSE;
    p->x += x, p->y += y;
    return TRUE;
}

BOOL ScreenToClient(HWND hwnd, LPPOINT p) {
    int x, y;
    if (!p || !window_origin(hwnd, x, y)) return FALSE;
    p->x -= x, p->y -= y;
    return TRUE;
}

BOOL SetWindowTextA(HWND hwnd, LPCSTR text) { return hwnd && SDL_SetWindowTitle(sdl(hwnd), text ? text : ""); }

// The window with the keyboard. Started from a terminal, macOS may leave the
// terminal active (it no longer lets an app take over on launch): until the
// game window has had the keyboard once, it counts as the active one, so the
// pad works and the menus run at full rate without a click on it first
HWND GetForegroundWindow() {
    static bool had_focus = false;
    SDL_Window* focus = SDL_GetKeyboardFocus();
    if (focus) {
        had_focus = true;
        return reinterpret_cast<HWND>(focus);
    }
    if (had_focus) return nullptr;
    int n = 0;
    SDL_Window** all = SDL_GetWindows(&n);
    SDL_Window* first = all && n > 0 && !(SDL_GetWindowFlags(all[0]) & SDL_WINDOW_NOT_FOCUSABLE) ? all[0] : nullptr;
    SDL_free(all);
    return reinterpret_cast<HWND>(first);
}

HMONITOR MonitorFromWindow(HWND hwnd, DWORD flags) {
    SDL_DisplayID id = hwnd ? SDL_GetDisplayForWindow(sdl(hwnd)) : 0;
    if (!id && flags != MONITOR_DEFAULTTONULL) id = SDL_GetPrimaryDisplay();
    return reinterpret_cast<HMONITOR>(uintptr_t(id));
}

BOOL GetMonitorInfoA(HMONITOR monitor, MONITORINFO* info) {
    SDL_DisplayID id = SDL_DisplayID(uintptr_t(monitor));
    SDL_Rect r, u;
    if (!info || !id || !SDL_GetDisplayBounds(id, &r)) return FALSE;
    if (!SDL_GetDisplayUsableBounds(id, &u)) u = r;
    // In pixels, as Windows reports them (SDL: points; 2 pixels each on a Retina screen)
    const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(id);
    float d = m && m->pixel_density > 0 ? m->pixel_density : 1.0f;
    auto px = [d](int v) { return LONG(std::lround(float(v) * d)); };
    info->rcMonitor = RECT{px(r.x), px(r.y), px(r.x + r.w), px(r.y + r.h)};
    info->rcWork = RECT{px(u.x), px(u.y), px(u.x + u.w), px(u.y + u.h)};
    info->dwFlags = id == SDL_GetPrimaryDisplay() ? MONITORINFOF_PRIMARY : 0;
    if (info->cbSize >= sizeof(MONITORINFOEXA))
        snprintf(static_cast<MONITORINFOEXA*>(info)->szDevice, CCHDEVICENAME, "%u", unsigned(id));
    return TRUE;
}

// device: the szDevice of GetMonitorInfoA (the SDL display id), or nullptr for the primary one
BOOL EnumDisplaySettingsA(LPCSTR device, DWORD mode_num, DEVMODEA* mode) {
    if (!mode) return FALSE;
    SDL_DisplayID id = device && *device ? SDL_DisplayID(strtoul(device, nullptr, 10)) : SDL_GetPrimaryDisplay();
    const SDL_DisplayMode* m = nullptr;
    SDL_DisplayMode** list = nullptr;
    if (mode_num == ENUM_CURRENT_SETTINGS || mode_num == ENUM_REGISTRY_SETTINGS) {
        m = SDL_GetCurrentDisplayMode(id);
    } else {
        int n = 0;
        list = SDL_GetFullscreenDisplayModes(id, &n);
        if (list && int(mode_num) < n) m = list[mode_num];
    }
    BOOL ok = FALSE;
    if (m) {   // real pixels, whatever the scaling (as Windows reports them)
        mode->dmPelsWidth = DWORD(float(m->w) * m->pixel_density + 0.5f);
        mode->dmPelsHeight = DWORD(float(m->h) * m->pixel_density + 0.5f);
        mode->dmDisplayFrequency = DWORD(m->refresh_rate + 0.5f);
        mode->dmBitsPerPel = 32;
        ok = TRUE;
    }
    SDL_free(list);
    return ok;
}

// No Windows display adapters to list (nvidia_card() in app.cpp: none, so no DLSS)
BOOL EnumDisplayDevicesA(LPCSTR, DWORD, DISPLAY_DEVICEA*, DWORD) { return FALSE; }

// ---- Time -------------------------------------------------------------------
BOOL QueryPerformanceCounter(LARGE_INTEGER* count) {
    count->QuadPart = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
    return TRUE;
}

BOOL QueryPerformanceFrequency(LARGE_INTEGER* freq) {
    freq->QuadPart = 1000000000LL;
    return TRUE;
}

// The refresh period of the display the game window is on (the first window;
// else the primary display), looked at again every second. No vblank time is
// known: a fixed phase, so the images still go out one refresh apart
HRESULT DwmGetCompositionTimingInfo(HWND, DWM_TIMING_INFO* info) {
    static std::mutex m;
    static double rate = 0;
    static int64_t checked = 0;
    static bool known = false;
    std::lock_guard<std::mutex> lock(m);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!known || now.QuadPart - checked > 1000000000LL) {
        known = true;
        checked = now.QuadPart;
        SDL_DisplayID id = 0;
        int n = 0;
        if (SDL_Window** windows = SDL_GetWindows(&n)) {
            if (n > 0) id = SDL_GetDisplayForWindow(windows[0]);
            SDL_free(windows);
        }
        if (!id) id = SDL_GetPrimaryDisplay();
        const SDL_DisplayMode* mode = id ? SDL_GetCurrentDisplayMode(id) : nullptr;
        rate = mode && mode->refresh_rate >= 20 && mode->refresh_rate <= 500 ? double(mode->refresh_rate) : 0;
    }
    if (!info || rate <= 0) return E_NOTIMPL;
    const ULONGLONG period = ULONGLONG(std::llround(1e9 / rate));
    info->rateRefresh.uiNumerator = uint32_t(std::llround(rate * 1000));
    info->rateRefresh.uiDenominator = 1000;
    info->qpcRefreshPeriod = period;
    info->rateCompose.uiNumerator = info->rateRefresh.uiNumerator;
    info->rateCompose.uiDenominator = 1000;
    info->qpcVBlank = ULONGLONG(now.QuadPart) / period * period;
    info->cRefresh = ULONGLONG(now.QuadPart) / period;
    info->qpcCompose = info->qpcVBlank;
    return S_OK;
}

ULONGLONG GetTickCount64() {
    return ULONGLONG(std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now().time_since_epoch()).count());
}
DWORD GetTickCount() { return DWORD(GetTickCount64()); }

void Sleep(DWORD ms) {
    if (ms == INFINITE) {
        for (;;) pause();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// ---- Threads ----------------------------------------------------------------
namespace {
struct ThreadHandle : Handle {
    pthread_t thread{};
    LPTHREAD_START_ROUTINE fn = nullptr;
    LPVOID param = nullptr;
    bool joined = false;
    ~ThreadHandle() override {
        if (!joined) pthread_detach(thread);
    }
};
void* thread_main(void* p) {
    auto* t = static_cast<ThreadHandle*>(p);
    return reinterpret_cast<void*>(uintptr_t(t->fn(t->param)));
}
}  // namespace

HANDLE CreateThread(LPSECURITY_ATTRIBUTES, SIZE_T stack, LPTHREAD_START_ROUTINE fn, LPVOID param, DWORD, LPDWORD id) {
    auto* t = new ThreadHandle;
    t->fn = fn;
    t->param = param;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (stack) {   // (the game's thread asks for 512 MB: reserved, only touched as it grows)
        long page = sysconf(_SC_PAGESIZE);
        stack = (stack + SIZE_T(page) - 1) / SIZE_T(page) * SIZE_T(page);
        pthread_attr_setstacksize(&attr, std::max<SIZE_T>(stack, PTHREAD_STACK_MIN));
    }
    int err = pthread_create(&t->thread, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        t->joined = true;
        delete t;
        t_last_error = DWORD(err);
        return nullptr;
    }
    if (id) *id = 0;
    return t;
}

DWORD WaitForSingleObject(HANDLE h, DWORD ms) {
    auto* t = dynamic_cast<ThreadHandle*>(static_cast<Handle*>(h));
    if (!t || is_std(h)) return WAIT_FAILED;
    if (ms != INFINITE) return WAIT_FAILED;   // (only waited for to the end)
    if (!t->joined) pthread_join(t->thread, nullptr), t->joined = true;
    return WAIT_OBJECT_0;
}

BOOL CloseHandle(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return FALSE;
    if (is_std(h)) return TRUE;
    delete static_cast<Handle*>(h);
    return TRUE;
}

// ---- Processes, environment, console ----------------------------------------
DWORD GetLastError() { return t_last_error; }
void SetLastError(DWORD code) { t_last_error = code; }

// As on Windows, no static destructors while the game thread still runs
void ExitProcess(UINT code) {
    fflush(nullptr);
    _exit(int(code));
}

char** sr2_environ() {
#if defined(__APPLE__)
    return *_NSGetEnviron();
#else
    return environ;
#endif
}

BOOL SetEnvironmentVariableA(LPCSTR name, LPCSTR value) {
    if (!name) return FALSE;
    return (value ? setenv(name, value, 1) : unsetenv(name)) == 0;
}

int _putenv(const char* name_value) {
    std::string s = name_value ? name_value : "";
    size_t eq = s.find('=');
    if (eq == std::string::npos || eq == 0) return -1;
    std::string name = s.substr(0, eq), value = s.substr(eq + 1);
    return value.empty() ? unsetenv(name.c_str()) : setenv(name.c_str(), value.c_str(), 1);
}

DWORD GetModuleFileNameA(HMODULE, LPSTR out, DWORD size) {
    if (!out || !size) return 0;
    std::string p = exe_path();
    DWORD n = DWORD(std::min<size_t>(p.size(), size - 1));
    memcpy(out, p.data(), n);
    out[n] = 0;
    return n;
}

DWORD GetModuleFileNameW(HMODULE, LPWSTR out, DWORD size) {
    if (!out || !size) return 0;
    std::wstring p = widen(exe_path());
    DWORD n = DWORD(std::min<size_t>(p.size(), size - 1));
    std::copy(p.begin(), p.begin() + n, out);
    out[n] = 0;
    return n;
}

LPWSTR GetCommandLineW() {
    static std::wstring line = [] {
        std::wstring s;
        for (const std::string& a : own_args()) {
            if (!s.empty()) s += L' ';
            bool quote = a.empty() || a.find_first_of(" \t\"") != std::string::npos;
            s += quote ? L"\"" + widen(a) + L"\"" : widen(a);
        }
        return s;
    }();
    return line.data();
}

HANDLE GetStdHandle(DWORD which) {
    switch (which) {
    case STD_INPUT_HANDLE: return &g_std[0];
    case STD_OUTPUT_HANDLE: return &g_std[1];
    case STD_ERROR_HANDLE: return &g_std[2];
    }
    return INVALID_HANDLE_VALUE;
}

DWORD GetFileType(HANDLE h) {
    if (!is_std(h)) return FILE_TYPE_UNKNOWN;
    struct stat st;
    if (fstat(static_cast<StdHandle*>(h)->fd, &st) != 0) return FILE_TYPE_UNKNOWN;
    if (S_ISREG(st.st_mode)) return FILE_TYPE_DISK;
    if (S_ISCHR(st.st_mode)) return FILE_TYPE_CHAR;
    if (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode)) return FILE_TYPE_PIPE;
    return FILE_TYPE_UNKNOWN;
}

BOOL AttachConsole(DWORD) { return FALSE; }
BOOL SetHandleInformation(HANDLE, DWORD, DWORD) { return TRUE; }   // (descriptors are inherited anyway)
BOOL WriteConsoleInputA(HANDLE, const INPUT_RECORD*, DWORD, LPDWORD written) {
    if (written) *written = 0;
    return FALSE;
}

BOOL CreateProcessW(LPCWSTR app, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD, LPVOID, LPCWSTR,
                    LPSTARTUPINFOW, LPPROCESS_INFORMATION pi) {
    std::string exe = app ? utf8(app) : exe_path();
    std::vector<std::string> args = own_args();
    if (args.empty()) args.push_back(exe);
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    int err = posix_spawn(&pid, exe.c_str(), nullptr, nullptr, argv.data(), sr2_environ());
    if (err != 0) {
        t_last_error = DWORD(err);
        return FALSE;
    }
    if (pi) *pi = PROCESS_INFORMATION{nullptr, nullptr, DWORD(pid), 0};
    return TRUE;
}

// ---- Files ------------------------------------------------------------------
HANDLE CreateFileA(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE) {
    t_last_error = ERROR_FILE_NOT_FOUND;
    return INVALID_HANDLE_VALUE;
}

BOOL CreateDirectoryA(LPCSTR path, LPSECURITY_ATTRIBUTES) {
    if (mkdir(posix_path(path).c_str(), 0755) == 0) return TRUE;
    set_error_from_errno();
    return FALSE;
}

DWORD GetFileAttributesA(LPCSTR path) {
    struct stat st;
    if (stat(posix_path(path).c_str(), &st) != 0) {
        set_error_from_errno();
        return INVALID_FILE_ATTRIBUTES;
    }
    DWORD a = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    if (access(posix_path(path).c_str(), W_OK) != 0) a |= FILE_ATTRIBUTE_READONLY;
    return a;
}

BOOL MoveFileExA(LPCSTR from, LPCSTR to, DWORD flags) {
    std::string f = posix_path(from), t = posix_path(to);
    if (!(flags & MOVEFILE_REPLACE_EXISTING) && access(t.c_str(), F_OK) == 0) {
        t_last_error = ERROR_ALREADY_EXISTS;
        return FALSE;
    }
    if (rename(f.c_str(), t.c_str()) == 0) return TRUE;
    set_error_from_errno();
    return FALSE;
}

DWORD GetFullPathNameA(LPCSTR path, DWORD size, LPSTR out, LPSTR* file_part) {
    std::error_code ec;
    std::string full = std::filesystem::absolute(posix_path(path), ec).lexically_normal().string();
    if (ec) return 0;
    if (full.size() + 1 > size) return DWORD(full.size() + 1);   // the size needed
    memcpy(out, full.c_str(), full.size() + 1);
    if (file_part) {
        size_t slash = full.find_last_of('/');
        *file_part = slash == std::string::npos || slash + 1 == full.size() ? nullptr : out + slash + 1;
    }
    return DWORD(full.size());
}

namespace {
struct FindHandle : Handle {
    DIR* dir = nullptr;
    std::string folder, pattern;
    ~FindHandle() override {
        if (dir) closedir(dir);
    }
    bool next(WIN32_FIND_DATAA* out) {
        while (dirent* e = readdir(dir)) {   // (case-insensitive, as Windows matches names)
            if (fnmatch(pattern.c_str(), e->d_name, FNM_CASEFOLD) != 0) continue;
            *out = WIN32_FIND_DATAA{};
            snprintf(out->cFileName, sizeof(out->cFileName), "%s", e->d_name);
            struct stat st;
            std::string full = folder + "/" + e->d_name;
            if (stat(full.c_str(), &st) == 0) {
                out->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
                out->nFileSizeHigh = DWORD(uint64_t(st.st_size) >> 32);
                out->nFileSizeLow = DWORD(uint64_t(st.st_size));
            }
            return true;
        }
        t_last_error = ERROR_NO_MORE_FILES;
        return false;
    }
};
}  // namespace

HANDLE FindFirstFileA(LPCSTR pattern, LPWIN32_FIND_DATAA out) {
    std::string p = posix_path(pattern);
    size_t slash = p.find_last_of('/');
    auto* h = new FindHandle;
    h->folder = slash == std::string::npos ? "." : p.substr(0, slash);
    h->pattern = slash == std::string::npos ? p : p.substr(slash + 1);
    if (h->pattern == "*.*") h->pattern = "*";   // (Windows: every name, with a dot or not)
    h->dir = opendir(h->folder.c_str());
    if (!h->dir) set_error_from_errno();
    if (!h->dir || !h->next(out)) {
        if (h->dir) t_last_error = ERROR_FILE_NOT_FOUND;
        delete h;
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

BOOL FindNextFileA(HANDLE h, LPWIN32_FIND_DATAA out) {
    auto* f = dynamic_cast<FindHandle*>(static_cast<Handle*>(h));
    return f && f->next(out);
}

BOOL FindClose(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) return FALSE;
    delete static_cast<Handle*>(h);
    return TRUE;
}

// ---- Sound ------------------------------------------------------------------
// The achievement chime: a WAV in memory (SND_MEMORY), played once through
// its own SDL audio stream, on top of the game's sound; nullptr stops it
BOOL PlaySoundW(LPCWSTR sound, HMODULE, DWORD flags) {
    static std::mutex m;
    static SDL_AudioStream* stream = nullptr;
    std::lock_guard<std::mutex> lock(m);
    if (stream) SDL_DestroyAudioStream(stream), stream = nullptr;
    if (!sound) return TRUE;
    if (!(flags & SND_MEMORY)) return FALSE;   // (only in-memory sounds are played by the game)
    const auto* riff = reinterpret_cast<const uint8_t*>(sound);
    if (memcmp(riff, "RIFF", 4) != 0) return FALSE;
    size_t size = 8 + (size_t(riff[4]) | size_t(riff[5]) << 8 | size_t(riff[6]) << 16 | size_t(riff[7]) << 24);
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) return FALSE;
    SDL_AudioSpec spec{};
    Uint8* pcm = nullptr;
    Uint32 len = 0;
    if (!SDL_LoadWAV_IO(SDL_IOFromConstMem(riff, size), true, &spec, &pcm, &len)) return FALSE;
    stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    bool ok = stream && SDL_PutAudioStreamData(stream, pcm, int(len)) && SDL_FlushAudioStream(stream) &&
              SDL_ResumeAudioStreamDevice(stream);
    SDL_free(pcm);
    return ok;
}
