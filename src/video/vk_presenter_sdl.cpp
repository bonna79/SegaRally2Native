// macOS/Linux port of vk_presenter.cpp: the window, its Vulkan surface and
// the input come from SDL3 instead of Win32. The Vulkan device, swapchain and
// frame code are the same as there (kept in step with it), plus what macOS
// needs: the portability enumeration and subset of MoltenVK / KosmicKrisp,
// and no VK_KHR_present_wait (limit_queue() and wait_present() then do
// nothing, as on a Windows driver without it).
//
// The keyboard and the mouse reach input_hook as the Win32 messages the game
// expects (WM_KEYDOWN with a Windows virtual key, WM_MOUSEMOVE...), with
// positions in pixels of the window's inside, as on Windows.
#include "vk_presenter.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "dlss.h"
#include "../common/clock.h"

namespace {

bool check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) {
        fprintf(stderr, "[vulkan] %s failed (%d)\n", what, int(r));
        return false;
    }
    return true;
}

SDL_Window* sdl(HWND h) { return reinterpret_cast<SDL_Window*>(h); }

bool has_extension(const std::vector<VkExtensionProperties>& avail, const char* name) {
    for (auto& a : avail)
        if (!strcmp(a.extensionName, name)) return true;
    return false;
}

std::vector<VkExtensionProperties> device_extensions(VkPhysicalDevice gpu) {
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> avail(count);
    vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, avail.data());
    return avail;
}

// The events this presenter handles, copied as SDL queues them: gamepad.cpp
// empties SDL's queue with SDL_PollEvent (and drops what is not a pad's), so
// they are taken by an event watch, which sees each one whoever pumps
std::vector<SDL_Event> g_events;
SDL_WindowID g_window_id = 0;

bool SDLCALL watch_events(void*, SDL_Event* e) {
    switch (e->type) {
    case SDL_EVENT_QUIT:
        g_events.push_back(*e);
        break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_WHEEL:
        if (e->window.windowID == g_window_id) g_events.push_back(*e);
        break;
    default:
        if (e->type >= SDL_EVENT_WINDOW_FIRST && e->type <= SDL_EVENT_WINDOW_LAST && e->window.windowID == g_window_id)
            g_events.push_back(*e);
        break;
    }
    return true;
}

// The Vulkan loader. SDL looks in the system's places (macOS: /usr/local/lib,
// where the LunarG SDK's "System Global Installation" puts it). Without that,
// the SDK where it was unpacked ($VULKAN_SDK, else the newest ~/VulkanSDK/*),
// Homebrew's, or one next to the game; its drivers (KosmicKrisp first, see
// driver_first) are named to the loader unless VK_DRIVER_FILES /
// VK_ICD_FILENAMES already are. Last, MoltenVK
// alone (it works without a loader)
// Which of an SDK's drivers to name first: KosmicKrisp (Mesa) on macOS, which
// runs the game where MoltenVK faults the GPU (texture pack images in SELECT
// CAR and the races: "MTLResourceUsage flags mismatch" under Metal's shader
// validation), then MoltenVK. SR2_DRIVER=moltenvk turns it round
static bool driver_first(const std::string& a, const std::string& b) {
    static const bool moltenvk = [] {
        const char* d = getenv("SR2_DRIVER");
        return d && SDL_strcasecmp(d, "moltenvk") == 0;
    }();
    auto rank = [](const std::string& n) {
        bool kk = n.find("kosmickrisp") != std::string::npos, mvk = n.find("MoltenVK") != std::string::npos;
        return moltenvk ? (mvk ? 0 : kk ? 1 : 2) : (kk ? 0 : mvk ? 1 : 2);
    };
    return rank(a) != rank(b) ? rank(a) < rank(b) : a < b;
}

bool load_vulkan_library() {
    namespace fs = std::filesystem;
    std::error_code ec;
#if defined(__APPLE__)
    // A self-contained SegaRally2.app (build.sh) brings its own loader and
    // drivers in Contents/Frameworks: those first, so it runs the same on a
    // Mac without the Vulkan SDK (SDL_GetBasePath: Contents/Resources/)
    if (const char* base = SDL_GetBasePath()) {
        fs::path frameworks = fs::path(base) / ".." / "Frameworks";
        fs::path loader = frameworks / "libvulkan.1.dylib";
        if (fs::exists(loader, ec)) {
            const bool named = getenv("VK_DRIVER_FILES") || getenv("VK_ICD_FILENAMES");
            std::vector<std::string> icds;
            if (!named) {
                // (manifests in Resources/vulkan/icd.d; older apps: Frameworks/share/vulkan/icd.d)
                for (const fs::path& dir : {fs::path(base) / "vulkan" / "icd.d", frameworks / "share" / "vulkan" / "icd.d"}) {
                    for (const auto& e : fs::directory_iterator(dir, ec))
                        if (e.path().extension() == ".json") icds.push_back(e.path().string());
                    if (!icds.empty()) break;
                }
                std::sort(icds.begin(), icds.end(), driver_first);
                if (!icds.empty()) setenv("VK_DRIVER_FILES", icds.front().c_str(), 1), setenv("VK_ICD_FILENAMES", icds.front().c_str(), 1);
            }
            if (SDL_Vulkan_LoadLibrary(loader.c_str())) {
                printf("[vulkan] the app's own loader%s%s\n", icds.empty() ? "" : ", driver ", icds.empty() ? "" : icds.front().c_str());
                return true;
            }
            if (!named) unsetenv("VK_DRIVER_FILES"), unsetenv("VK_ICD_FILENAMES");
        }
    }
    // The system's loader (the SDK installed globally) finds every driver it
    // has, and the game took the first one listed: MoltenVK. Name the
    // preferred one of /usr/local's drivers to it, as for an unpacked SDK below
    if (!getenv("VK_DRIVER_FILES") && !getenv("VK_ICD_FILENAMES")) {
        std::vector<std::string> icds;
        for (const char* dir : {"/usr/local/share/vulkan/icd.d", "/opt/homebrew/share/vulkan/icd.d"})
            for (const auto& e : fs::directory_iterator(dir, ec))
                if (e.path().extension() == ".json") icds.push_back(e.path().string());
        std::sort(icds.begin(), icds.end(), driver_first);
        if (!icds.empty()) {
            setenv("VK_DRIVER_FILES", icds.front().c_str(), 1);
            setenv("VK_ICD_FILENAMES", icds.front().c_str(), 1);
        }
        if (SDL_Vulkan_LoadLibrary(nullptr)) {
            if (!icds.empty()) printf("[vulkan] system loader, driver %s\n", icds.front().c_str());
            return true;
        }
        unsetenv("VK_DRIVER_FILES");
        unsetenv("VK_ICD_FILENAMES");
    } else
#endif
    if (SDL_Vulkan_LoadLibrary(nullptr)) return true;
    std::vector<fs::path> roots;   // each with lib/ and share/vulkan/icd.d/
    if (const char* sdk = getenv("VULKAN_SDK"); sdk && *sdk) roots.push_back(sdk);
    if (const char* home = getenv("HOME"); home && *home) {
        std::vector<fs::path> versions;
        for (const auto& e : fs::directory_iterator(fs::path(home) / "VulkanSDK", ec)) versions.push_back(e.path());
        std::sort(versions.begin(), versions.end(), [](const fs::path& a, const fs::path& b) {
            auto parts = [](const std::string& v) {   // "1.4.363.1" -> {1, 4, 363, 1}
                std::vector<long> n;
                for (const char* p = v.c_str(); *p;)
                    if (*p >= '0' && *p <= '9') n.push_back(strtol(p, const_cast<char**>(&p), 10));
                    else p++;
                return n;
            };
            return parts(a.filename().string()) > parts(b.filename().string());   // newest first
        });
        for (const fs::path& v : versions) roots.push_back(v / "macOS"), roots.push_back(v / "x86_64");
    }
    if (const char* base = SDL_GetBasePath()) {   // next to the game (and an app's Frameworks)
        roots.push_back(base);
        roots.push_back(fs::path(base) / ".." / "Frameworks");
    }
    for (const char* prefix : {"/opt/homebrew", "/usr/local", "/usr"}) roots.push_back(prefix);
#if defined(__APPLE__)
    const char* loader_names[] = {"libvulkan.1.dylib", "libvulkan.dylib"};
    const char* moltenvk = "libMoltenVK.dylib";
#else
    const char* loader_names[] = {"libvulkan.so.1", "libvulkan.so"};
    const char* moltenvk = nullptr;
#endif
    const bool drivers_named = getenv("VK_DRIVER_FILES") || getenv("VK_ICD_FILENAMES");
    for (const fs::path& root : roots) {
        for (const fs::path& lib : {root / "lib", root}) {
            for (const char* name : loader_names) {
                fs::path loader = lib / name;
                if (!fs::exists(loader, ec)) continue;
                if (!drivers_named) {   // the drivers that came with it, the preferred one first
                    std::vector<std::string> icds;
                    for (const auto& e : fs::directory_iterator(root / "share" / "vulkan" / "icd.d", ec))
                        if (e.path().extension() == ".json") icds.push_back(e.path().string());
                    std::sort(icds.begin(), icds.end(), driver_first);
                    if (!icds.empty()) setenv("VK_DRIVER_FILES", icds.front().c_str(), 1), setenv("VK_ICD_FILENAMES", icds.front().c_str(), 1);
                }
                if (SDL_Vulkan_LoadLibrary(loader.c_str())) {
                    printf("[vulkan] loader %s%s%s\n", loader.c_str(), getenv("VK_DRIVER_FILES") ? ", driver " : "",
                           getenv("VK_DRIVER_FILES") ? getenv("VK_DRIVER_FILES") : "");
                    return true;
                }
                if (!drivers_named) unsetenv("VK_DRIVER_FILES"), unsetenv("VK_ICD_FILENAMES");
            }
        }
    }
    for (const fs::path& root : roots) {
        if (!moltenvk) break;
        for (const fs::path& lib : {root / "lib", root}) {
            fs::path mvk = lib / moltenvk;
            if (fs::exists(mvk, ec) && SDL_Vulkan_LoadLibrary(mvk.c_str())) {
                printf("[vulkan] MoltenVK without a loader: %s\n", mvk.c_str());
                return true;
            }
        }
    }
    return false;
}

}  // namespace

void vk_image_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                      VkImageAspectFlags aspect, uint32_t layers) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, 0, 1, 0, layers};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &b);
}

VkShaderModule VkPresenter::shader_module(const uint32_t* code, size_t bytes) const {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(device_, &ci, nullptr, &m);
    return m;
}

uint32_t VkPresenter::find_memory(uint32_t type_bits, VkMemoryPropertyFlags flags) const {
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(gpu_, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; i++)
        if ((type_bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) return i;
    return UINT32_MAX;
}

// SDL's events as the Win32 messages of vk_presenter.cpp's wndproc
bool VkPresenter::pump() {
    SDL_PumpEvents();
    std::vector<SDL_Event> events;
    events.swap(g_events);
    SDL_Window* w = sdl(hwnd_);
    float density = w ? SDL_GetWindowPixelDensity(w) : 1.0f;
    auto hook = [&](UINT msg, WPARAM wp, LPARAM lp) { return input_hook && input_hook(msg, wp, lp); };
    auto buttons = [] {
        SDL_MouseButtonFlags b = SDL_GetMouseState(nullptr, nullptr);
        WPARAM wp = 0;
        if (b & SDL_BUTTON_LMASK) wp |= 0x0001;   // MK_LBUTTON
        if (b & SDL_BUTTON_RMASK) wp |= 0x0002;   // MK_RBUTTON
        if (b & SDL_BUTTON_MMASK) wp |= 0x0010;   // MK_MBUTTON
        return wp;
    };
    for (const SDL_Event& e : events) {
        switch (e.type) {
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            quit_ = true;
            break;
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
            resized_ = true;
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED: on_activate(true); break;
        case SDL_EVENT_WINDOW_FOCUS_LOST: on_activate(false); break;
        case SDL_EVENT_KEY_DOWN: {
            int vk = sr2_vk_from_scancode(int(e.key.scancode));
            if (!vk) break;
            if (e.key.mod & SDL_KMOD_ALT) {   // WM_SYSKEYDOWN on Windows: only Alt+Enter (Option+Return) is used
                if (vk == VK_RETURN && !e.key.repeat) toggle_fullscreen();
                break;
            }
            if (e.key.mod & SDL_KMOD_GUI) break;   // Cmd+Q, Cmd+H...: macOS's own
            // lParam: the repeat count, the scan code, and bit 30 for a key already down (auto repeat)
            LPARAM lp = 1 | (LPARAM(e.key.scancode & 0xFF) << 16) | (e.key.repeat ? (LPARAM(1) << 30) : 0);
            if (hook(WM_KEYDOWN, WPARAM(vk), lp)) break;
            if (vk == VK_ESCAPE) quit_ = true;
            if (vk == VK_F11 && !e.key.repeat) toggle_fullscreen();
            break;
        }
        case SDL_EVENT_MOUSE_MOTION: {
            int x = int(std::lround(e.motion.x * density)), y = int(std::lround(e.motion.y * density));
            hook(WM_MOUSEMOVE, buttons(), MAKELPARAM(x, y));
            break;
        }
        case SDL_EVENT_MOUSE_BUTTON_DOWN: {
            int x = int(std::lround(e.button.x * density)), y = int(std::lround(e.button.y * density));
            if (e.button.button == SDL_BUTTON_LEFT) hook(WM_LBUTTONDOWN, buttons(), MAKELPARAM(x, y));
            else if (e.button.button == SDL_BUTTON_RIGHT) hook(WM_RBUTTONDOWN, buttons(), MAKELPARAM(x, y));
            break;
        }
        case SDL_EVENT_MOUSE_WHEEL: {
            // WHEEL_DELTA (120) a notch, away from the player positive; the position on the screen
            static float rest = 0;
            float notches = e.wheel.y * (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1.0f : 1.0f);
            rest += notches * WHEEL_DELTA;
            int delta = int(rest);
            if (delta == 0) break;
            rest -= float(delta);
            POINT p{LONG(std::lround(e.wheel.mouse_x * density)), LONG(std::lround(e.wheel.mouse_y * density))};
            ClientToScreen(hwnd_, &p);
            hook(WM_MOUSEWHEEL, MAKEWPARAM(buttons(), delta), MAKELPARAM(p.x, p.y));
            break;
        }
        }
    }
    return !quit_;
}

void VkPresenter::set_cursor_visible(bool visible) {
    if (visible == show_cursor_) return;
    show_cursor_ = visible;
    if (visible) SDL_ShowCursor();
    else SDL_HideCursor();   // (only over the window, as on Windows)
}

void VkPresenter::toggle_fullscreen() {
    if (fullscreen_) set_mode(0, 0, 0);
    else set_mode(full_mode_, full_w_, full_h_);
}

// Exclusive full screen and Cmd+Tab: SDL gives the desktop's mode back and
// minimises the window by itself (SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS)
void VkPresenter::on_activate(bool active) {
    if (active) resized_ = true;
}

void VkPresenter::restore_display() {   // the monitor back to the desktop's mode
    if (!changed_display_ || !hwnd_) return;
    SDL_SetWindowFullscreenMode(sdl(hwnd_), nullptr);
    changed_display_ = false;
}

void VkPresenter::set_mode(int mode, int w, int h) {
    static const bool dry_run = getenv("SR2_DISPLAY_DRYRUN") != nullptr;
    mode = std::clamp(mode, 0, 2);
    SDL_Window* win = sdl(hwnd_);
    SDL_DisplayID display = SDL_GetDisplayForWindow(win);
    if (!display) display = SDL_GetPrimaryDisplay();
    if (mode) full_mode_ = mode, full_w_ = w, full_h_ = h;
    // Exclusive: the display's own mode closest to w x h (in pixels; SDL's modes are in points)
    SDL_DisplayMode exclusive{};
    bool have_exclusive = false;
    if (mode == 2 && w > 0 && h > 0) {
        int n = 0;
        SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(display, &n);
        for (int i = 0; i < n && !have_exclusive; i++)
            if (std::lround(modes[i]->w * modes[i]->pixel_density) == w && std::lround(modes[i]->h * modes[i]->pixel_density) == h)
                exclusive = *modes[i], have_exclusive = true;
        SDL_free(modes);
    }
    if (dry_run) {   // tests: nothing changes on the screen
        printf("[display] dry run: mode %d, %dx%d%s\n", mode, w, h,
               mode == 2 && w > 0 ? (have_exclusive ? " (the monitor can take it)" : " (refused)") : "");
        mode_ = mode;
        fullscreen_ = mode != 0;
        return;
    }
    if (mode != 2) restore_display();
    if (mode == 0) {
        if (fullscreen_) SDL_SetWindowFullscreen(win, false), SDL_SyncWindow(win);
        if (w > 0 && h > 0) {   // RESOLUTION: the window's inside; smaller (same shape) where it does not fit, centred
            SDL_RestoreWindow(win);
            float d = SDL_GetWindowPixelDensity(win);
            if (d <= 0) d = 1;
            SDL_Rect work;
            if (!SDL_GetDisplayUsableBounds(display, &work)) SDL_GetDisplayBounds(display, &work);
            int top = 0, left = 0, bottom = 0, right = 0;   // the title bar and borders, in points
            SDL_GetWindowBordersSize(win, &top, &left, &bottom, &right);
            int bw = left + right, bh = top + bottom;
            double pw = w / d, ph = h / d;   // in points
            double k = std::min({1.0, double(work.w - bw) / pw, double(work.h - bh) / ph});
            int cw = std::max(320, int(pw * k + 0.5)), ch = std::max(240, int(ph * k + 0.5));
            SDL_SetWindowSize(win, cw, ch);
            SDL_SetWindowPosition(win, work.x + (work.w - cw - bw) / 2 + left, work.y + (work.h - ch - bh) / 2 + top);
            SDL_SyncWindow(win);
        }
        RECT got;
        GetClientRect(hwnd_, &got);
        printf("[display] window: asked %dx%d, inside now %dx%d\n", w, h, int(got.right), int(got.bottom));
    } else {
        if (mode == 2 && w > 0 && h > 0) {   // the monitor to that mode while the game is full screen
            if (have_exclusive && SDL_SetWindowFullscreenMode(win, &exclusive)) {
                changed_display_ = true;
            } else {   // BORDERLESS instead (the menu shows it)
                printf("[display] the monitor did not take %dx%d: BORDERLESS instead\n", w, h);
                SDL_SetWindowFullscreenMode(win, nullptr);
                mode = 1;
            }
        } else {
            SDL_SetWindowFullscreenMode(win, nullptr);   // borderless at the desktop's resolution
        }
        SDL_SetWindowFullscreen(win, true);
        SDL_SyncWindow(win);
    }
    mode_ = mode;
    fullscreen_ = mode != 0;
    resized_ = true;
}

// In pixels, as Windows reports them (the desktop's resolution)
RECT VkPresenter::monitor_rect() const {
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoA(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY), &mi);
    return mi.rcMonitor;
}

std::vector<std::pair<int, int>> VkPresenter::display_modes() const {
    std::vector<std::pair<int, int>> modes;
    MONITORINFOEXA mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoA(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY), &mi);
    DEVMODEA dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsA(mi.szDevice, i, &dm); i++)
        if (dm.dmBitsPerPel >= 24 && dm.dmPelsWidth >= 800 && dm.dmPelsHeight >= 600)
            modes.push_back({int(dm.dmPelsWidth), int(dm.dmPelsHeight)});
    std::sort(modes.begin(), modes.end());
    modes.erase(std::unique(modes.begin(), modes.end()), modes.end());
    if (getenv("LW_ALL_MODES")) return modes;   // debugging aid: the list before the filter below
    // Only the usual shapes (4:3, 5:4, 16:10, 16:9, the 21:9 ones, 32:9; within 0.2 %,
    // even sizes), plus the desktop's mode and the largest (the monitor's own)
    DEVMODEA cur{};
    cur.dmSize = sizeof(cur);
    EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &cur);
    std::pair<int, int> desktop{int(cur.dmPelsWidth), int(cur.dmPelsHeight)}, largest = modes.empty() ? desktop : modes.back();
    for (const auto& m : modes)
        if (m.first * m.second > largest.first * largest.second) largest = m;
    static const double SHAPES[] = {4.0 / 3, 5.0 / 4, 16.0 / 10, 16.0 / 9, 64.0 / 27, 43.0 / 18, 12.0 / 5, 32.0 / 9};
    std::vector<std::pair<int, int>> usual;
    for (const auto& m : modes) {
        double a = double(m.first) / m.second;
        bool shape = false;
        for (double s : SHAPES) shape = shape || std::abs(a / s - 1) < 0.002;
        if ((shape && m.first % 2 == 0 && m.second % 2 == 0) || m == desktop || m == largest) usual.push_back(m);
    }
    if (std::find(usual.begin(), usual.end(), desktop) == usual.end() && desktop.first > 0) usual.push_back(desktop);
    std::sort(usual.begin(), usual.end());
    return usual;
}

bool VkPresenter::init(const char* title, int width, int height, bool with_ngx) {
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");   // (as gamepad.cpp: Ctrl+C stays the terminal's)
    // macOS: full screen in a Space of its own, as macOS's own full screen, so
    // that macOS turns Game Mode on (the game first on the CPU and GPU, the
    // Bluetooth pads read twice as often); SR2_MAC_SPACES=0: at once instead,
    // without the slide (and without Game Mode)
    {
        const char* e = getenv("SR2_MAC_SPACES");
        SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, e && strcmp(e, "0") == 0 ? "0" : "1");
    }
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        fprintf(stderr, "[video] SDL video: %s\n", SDL_GetError());
        return false;
    }
    // The Vulkan loader (macOS: libvulkan, else MoltenVK directly) for volk
    if (!load_vulkan_library()) {
        fprintf(stderr, "[vulkan] no Vulkan loader: %s (macOS: install the LunarG Vulkan SDK)\n", SDL_GetError());
        return false;
    }
    volkInitializeCustom(reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr()));

    // Debugging aid: LW_BACKGROUND, a window that does not take the keyboard
    static const bool background = getenv("LW_BACKGROUND") != nullptr;
    SDL_WindowFlags flags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN;
    if (background) flags |= SDL_WINDOW_NOT_FOCUSABLE;
    SDL_Window* win = SDL_CreateWindow(title, width, height, flags);
    if (!win) {
        fprintf(stderr, "[video] SDL_CreateWindow: %s\n", SDL_GetError());
        return false;
    }
    // width x height is the inside in pixels, as on Windows: in points on a Retina screen
    float density = SDL_GetWindowPixelDensity(win);
    if (density > 1.0f) SDL_SetWindowSize(win, int(width / density + 0.5f), int(height / density + 0.5f));
    if (const char* at = getenv("SR2_WINDOW_POS")) {   // debugging aid: the window there
        int x = 0, y = 0;
        if (sscanf(at, "%d,%d", &x, &y) == 2) SDL_SetWindowPosition(win, x, y);
    } else {
        SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
    SDL_ShowWindow(win);
    // started from a terminal the game is not the active app, so pad and keys went elsewhere
    if (!background) SDL_RaiseWindow(win);
    SDL_HideCursor();   // the renderer draws its own crosshair (menus ask for the arrow)
    hwnd_ = reinterpret_cast<HWND>(win);
    g_window_id = SDL_GetWindowID(win);
    SDL_AddEventWatch(watch_events, nullptr);

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Sega Rally 2 Native";
    app.apiVersion = VK_API_VERSION_1_3;
    std::vector<std::string> inst_names;
    {
        Uint32 n = 0;
        char const* const* sdl_ext = SDL_Vulkan_GetInstanceExtensions(&n);
        for (Uint32 i = 0; i < n; i++) inst_names.push_back(sdl_ext[i]);
    }
    uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> avail(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, avail.data());
    auto add_inst = [&](const std::string& e) {
        if (has_extension(avail, e.c_str()) && std::find(inst_names.begin(), inst_names.end(), e) == inst_names.end())
            inst_names.push_back(e);
    };
    // MoltenVK / KosmicKrisp are "portability" drivers: listed only when asked for
    bool portability = has_extension(avail, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    if (portability) add_inst(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    add_inst(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
    if (with_ngx)
        for (const std::string& e : dlss::instance_extensions()) add_inst(e);
    std::vector<const char*> inst_ext;
    for (auto& e : inst_names) inst_ext.push_back(e.c_str());
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = uint32_t(inst_ext.size());
    ici.ppEnabledExtensionNames = inst_ext.data();
    if (portability) ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    if (!check(vkCreateInstance(&ici, nullptr, &instance_), "vkCreateInstance")) return false;
    volkLoadInstance(instance_);

    if (!SDL_Vulkan_CreateSurface(win, instance_, nullptr, &surface_)) {
        fprintf(stderr, "[vulkan] SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
        return false;
    }

    // GPU: prefer a discrete one with Vulkan 1.3 and a graphics queue that can present
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance_, &n, nullptr);
    std::vector<VkPhysicalDevice> gpus(n);
    vkEnumeratePhysicalDevices(instance_, &n, gpus.data());
    int best_score = -1;
    std::string driver_name;   // (of the GPU chosen)
    for (auto g : gpus) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(g, &p);
        // The driver behind it: the same Apple GPU is listed once per driver
        // (MoltenVK, KosmicKrisp) when the SDK's loader finds both
        VkPhysicalDeviceDriverProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        if (p.apiVersion >= VK_API_VERSION_1_2) {
            p2.pNext = &dp;
            vkGetPhysicalDeviceProperties2(g, &p2);
        }
        printf("[vulkan] %s: Vulkan %u.%u (%s)\n", p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
               VK_API_VERSION_MINOR(p.apiVersion), dp.driverName[0] ? dp.driverName : "driver ?");
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        // KosmicKrisp before MoltenVK (load_vulkan_library: MoltenVK faults the GPU
        // on the texture pack); SR2_DRIVER=moltenvk the other way round
        int driver_pref = 0;
        {
            std::string name = dp.driverName;
            for (char& c : name) c = char(std::tolower((unsigned char)c));
            const char* want = getenv("SR2_DRIVER");
            bool mvk_first = want && SDL_strcasecmp(want, "moltenvk") == 0;
            if (name.find("kosmickrisp") != std::string::npos) driver_pref = mvk_first ? 1 : 2;
            else if (name.find("moltenvk") != std::string::npos) driver_pref = mvk_first ? 2 : 1;
        }
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, qs.data());
        for (uint32_t q = 0; q < qn; q++) {
            VkBool32 present = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(g, q, surface_, &present);
            if (!(qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !present) continue;
            int score = (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1) * 10 + driver_pref;
            if (score > best_score) {
                best_score = score;
                gpu_ = g;
                queue_family_ = q;
                device_name_ = p.deviceName;
                driver_name = dp.driverName;
            }
            break;
        }
    }
    if (!gpu_) {
        fprintf(stderr, "[vulkan] no GPU with Vulkan 1.3 that can present to the window\n");
        return false;
    }
    printf("[vulkan] using %s (%s)\n", device_name_.c_str(), driver_name.empty() ? "driver ?" : driver_name.c_str());

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const std::vector<VkExtensionProperties> dev_avail = device_extensions(gpu_);
    std::vector<std::string> dev_names = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    // A portability driver lists this one, and then it must be enabled
    if (has_extension(dev_avail, "VK_KHR_portability_subset")) dev_names.push_back("VK_KHR_portability_subset");
    if (with_ngx)   // only the ones this GPU/driver actually offers
        for (const std::string& e : dlss::device_extensions(instance_, gpu_))
            if (has_extension(dev_avail, e.c_str()) && std::find(dev_names.begin(), dev_names.end(), e) == dev_names.end())
                dev_names.push_back(e);
    // Present ids and waiting for them: when each image is really on screen (not on MoltenVK)
    VkPhysicalDevicePresentWaitFeaturesKHR fwait{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
    VkPhysicalDevicePresentIdFeaturesKHR fid{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
    fid.pNext = &fwait;
    if (has_extension(dev_avail, VK_KHR_PRESENT_ID_EXTENSION_NAME) && has_extension(dev_avail, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        query.pNext = &fid;
        vkGetPhysicalDeviceFeatures2(gpu_, &query);
        present_wait_ = fid.presentId && fwait.presentWait;
    }
    // MetalFX (SR2_METALFX): images whose memory Metal can see (as a heap), and
    // timeline semaphores to order the Metal queue between two submissions
    // (on by default on macOS, SR2_METALFX=0 off; elsewhere only when asked for)
#ifdef __APPLE__
    const bool metalfx_on = !getenv("SR2_METALFX") || strcmp(getenv("SR2_METALFX"), "0") != 0;
#else
    const bool metalfx_on = getenv("SR2_METALFX") && strcmp(getenv("SR2_METALFX"), "0") != 0;
#endif
    bool want_metal = metalfx_on && has_extension(dev_avail, "VK_EXT_external_memory_metal");
    if (metalfx_on && !want_metal) printf("[metalfx] the driver has no VK_EXT_external_memory_metal\n");
    if (want_metal) dev_names.push_back("VK_EXT_external_memory_metal");
    if (present_wait_) {
        dev_names.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
        dev_names.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
    }
    // Ray queries: only with all three extensions and their features, and not on
    // integrated GPUs (vk_presenter.cpp has the reasons; Apple's GPUs count as one)
    VkPhysicalDeviceAccelerationStructureFeaturesKHR fas{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR frq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    {
        bool found = has_extension(dev_avail, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                     has_extension(dev_avail, VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
                     has_extension(dev_avail, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(gpu_, &p);
        static const bool any_gpu = getenv("SR2_RT_ANY_GPU") && atoi(getenv("SR2_RT_ANY_GPU")) != 0;
        bool too_weak = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU && !any_gpu;
        if (found && too_weak)
            printf("[vulkan] ray tracing left off: %s is an integrated GPU (SR2_RT_ANY_GPU=1 to try it)\n", p.deviceName);
        if (found && !too_weak) {
            VkPhysicalDeviceVulkan12Features have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
            frq.pNext = &have;
            fas.pNext = &frq;
            VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            query.pNext = &fas;
            vkGetPhysicalDeviceFeatures2(gpu_, &query);
            ray_query_ = fas.accelerationStructure && frq.rayQuery && have.bufferDeviceAddress;
        }
        if (ray_query_) {
            for (const char* e : {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME,
                                  VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME})
                if (std::find(dev_names.begin(), dev_names.end(), e) == dev_names.end()) dev_names.push_back(e);
            fas = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
            fas.accelerationStructure = VK_TRUE;
            frq = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
            frq.rayQuery = VK_TRUE;
            fas.pNext = &frq;
        }
    }
    std::vector<const char*> dev_ext;
    for (auto& e : dev_names) dev_ext.push_back(e.c_str());
    // The features the renderer uses, each only if the driver has it (a portability
    // driver may lack some: then device creation would fail with all of them asked)
    VkPhysicalDeviceVulkan12Features have12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features have13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    have13.pNext = &have12;
    VkPhysicalDeviceFeatures2 have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    have.pNext = &have13;
    vkGetPhysicalDeviceFeatures2(gpu_, &have);
    if (!have13.dynamicRendering) {
        fprintf(stderr, "[vulkan] %s has no dynamic rendering (Vulkan 1.3): update MoltenVK / the Vulkan SDK\n", device_name_.c_str());
        return false;
    }
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    // Texture pack: an array of replacement images indexed per polygon
    f12.descriptorBindingPartiallyBound = have12.descriptorBindingPartiallyBound;
    f12.descriptorBindingUpdateUnusedWhilePending = have12.descriptorBindingUpdateUnusedWhilePending;
    f12.shaderSampledImageArrayNonUniformIndexing = have12.shaderSampledImageArrayNonUniformIndexing;
    f12.runtimeDescriptorArray = have12.runtimeDescriptorArray;
    if (!have12.runtimeDescriptorArray) fprintf(stderr, "[vulkan] the driver has no runtimeDescriptorArray\n");
    update_after_bind_ = have12.descriptorBindingSampledImageUpdateAfterBind;
    f12.descriptorBindingSampledImageUpdateAfterBind = have12.descriptorBindingSampledImageUpdateAfterBind;
    if (with_ngx) f12.bufferDeviceAddress = have12.bufferDeviceAddress;   // NGX reads its own buffers through device addresses
    if (ray_query_) f12.bufferDeviceAddress = VK_TRUE;   // acceleration structures are built from buffer addresses
    metal_interop_ = want_metal && have12.timelineSemaphore;
    f12.timelineSemaphore = metal_interop_ ? VK_TRUE : VK_FALSE;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.pNext = &f12;
    f13.dynamicRendering = VK_TRUE;
    if (present_wait_) {
        fwait.pNext = f13.pNext;
        f13.pNext = &fid;
    }
    if (ray_query_) {
        frq.pNext = f13.pNext;
        f13.pNext = &fas;
    }
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features.pNext = &f13;
    features.features.samplerAnisotropy = have.features.samplerAnisotropy;
    // Reads past a buffer's end or an image's edge give zeros instead of whatever
    // is there: Metal has no such guard of its own, and a stray read faults the
    // GPU (the device lost) where a Windows driver would let it pass
    features.features.robustBufferAccess = have.features.robustBufferAccess;
    f13.robustImageAccess = have13.robustImageAccess;
    printf("[vulkan] robust buffer access %s, robust image access %s\n", have.features.robustBufferAccess ? "on" : "off",
           have13.robustImageAccess ? "on" : "off");
    // DLAA: the translucent pass blends colour but leaves the motion vectors alone
    // (vk_presenter.cpp: on wherever the GPU has it)
    independent_blend_ = have.features.independentBlend == VK_TRUE;
    features.features.independentBlend = independent_blend_ ? VK_TRUE : VK_FALSE;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &features;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(dev_ext.size());
    dci.ppEnabledExtensionNames = dev_ext.data();
    if (!check(vkCreateDevice(gpu_, &dci, nullptr, &device_), "vkCreateDevice")) return false;
    volkLoadDevice(device_);
    vkGetDeviceQueue(device_, queue_family_, 0, &queue_);

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = queue_family_;
    vkCreateCommandPool(device_, &pci, nullptr, &pool_);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    vkAllocateCommandBuffers(device_, &cai, &cmd_);
    if (metal_interop_) vkAllocateCommandBuffers(device_, &cai, &cmd2_);
    VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vkCreateSemaphore(device_, &semi, nullptr, &acquired_);
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(device_, &fi, nullptr, &fence_);

    return create_swapchain();
}

bool VkPresenter::create_swapchain() {
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu_, surface_, &caps);
    extent_ = caps.currentExtent;
    if (extent_.width == 0xFFFFFFFFu) {   // (Wayland, some MoltenVK versions: the window's size decides)
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(sdl(hwnd_), &w, &h);
        extent_.width = std::clamp(uint32_t(w), caps.minImageExtent.width, caps.maxImageExtent.width);
        extent_.height = std::clamp(uint32_t(h), caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (extent_.width == 0 || extent_.height == 0) return false;   // minimized

    uint32_t fn = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(gpu_, surface_, &fn, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fn);
    vkGetPhysicalDeviceSurfaceFormatsKHR(gpu_, surface_, &fn, formats.data());
    if (formats.empty()) return false;
    VkSurfaceFormatKHR format = formats[0];
    for (auto& f : formats)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM) format = f;
    format_ = format.format;

    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surface_;
    ci.minImageCount = std::min(std::max(caps.minImageCount, 3u), caps.maxImageCount ? caps.maxImageCount : 8u);
    ci.imageFormat = format.format;
    ci.imageColorSpace = format.colorSpace;
    ci.imageExtent = extent_;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                            ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                            : VkCompositeAlphaFlagBitsKHR(caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha);
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;   // vsync at the monitor's refresh rate
    static int logged_mode = -1;
    struct LogMode {   // (once per change: which present mode the swapchain got)
        const VkSwapchainCreateInfoKHR& ci;
        ~LogMode() {
            if (int(ci.presentMode) != logged_mode) {
                logged_mode = int(ci.presentMode);
                printf("[video] present mode %d (0 immediate, 1 mailbox, 2 fifo, 3 fifo relaxed)\n", logged_mode);
            }
        }
    } log_mode{ci};
    if (vsync_ == 2 && !getenv("LW_NO_VSYNC")) {   // VSYNC ADAPTIVE
        uint32_t pn = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &pn, nullptr);
        std::vector<VkPresentModeKHR> pm(pn);
        vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &pn, pm.data());
        for (VkPresentModeKHR m : pm)
            if (m == VK_PRESENT_MODE_FIFO_RELAXED_KHR) ci.presentMode = m;
        if (ci.presentMode != VK_PRESENT_MODE_FIFO_RELAXED_KHR) printf("[video] VSYNC ADAPTIVE: not offered by the driver, VSYNC ON instead\n");
    }
    if (!vsync_ || getenv("LW_NO_VSYNC")) {   // VSYNC OFF (LW_NO_VSYNC=1: as when the driver forces it off)
        uint32_t pn = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &pn, nullptr);
        std::vector<VkPresentModeKHR> pm(pn);
        vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &pn, pm.data());
        for (VkPresentModeKHR m : pm)
            if (m == VK_PRESENT_MODE_IMMEDIATE_KHR && ci.presentMode == VK_PRESENT_MODE_FIFO_KHR) ci.presentMode = m;
        for (VkPresentModeKHR m : pm)   // MAILBOX first: no tearing, the newest picture at each refresh
            if (m == VK_PRESENT_MODE_MAILBOX_KHR && !getenv("LW_NO_VSYNC")) ci.presentMode = m;
    }
    ci.clipped = VK_TRUE;
    std::unique_lock<std::shared_mutex> lock(swapchain_mutex_);
    swapchain_first_id_ = present_id_ + 1;
    VkSwapchainKHR old = swapchain_;
    ci.oldSwapchain = old;
    if (!check(vkCreateSwapchainKHR(device_, &ci, nullptr, &swapchain_), "vkCreateSwapchainKHR")) return false;
    for (uint32_t i = 0; i < image_count_; i++)
        if (views_[i]) vkDestroyImageView(device_, views_[i], nullptr);
    if (old) vkDestroySwapchainKHR(device_, old, nullptr);

    // The driver decides how many images the swapchain holds: ask, then fetch
    if (!check(vkGetSwapchainImagesKHR(device_, swapchain_, &image_count_, nullptr), "vkGetSwapchainImagesKHR")) return false;
    images_.assign(image_count_, VK_NULL_HANDLE);
    views_.assign(image_count_, VK_NULL_HANDLE);
    if (!check(vkGetSwapchainImagesKHR(device_, swapchain_, &image_count_, images_.data()), "vkGetSwapchainImagesKHR")) return false;
    if (rendered_.size() < image_count_) rendered_.resize(image_count_, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < image_count_; i++) {
        if (!rendered_[i]) vkCreateSemaphore(device_, &semi, nullptr, &rendered_[i]);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = images_[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format_;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCreateImageView(device_, &vi, nullptr, &views_[i]);
    }
    return true;
}

void VkPresenter::destroy_swapchain() {
    std::unique_lock<std::shared_mutex> lock(swapchain_mutex_);
    for (uint32_t i = 0; i < image_count_; i++)
        if (views_[i]) vkDestroyImageView(device_, views_[i], nullptr);
    if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
}

void VkPresenter::run_once(const std::function<void(VkCommandBuffer)>& fn) {
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    vkAllocateCommandBuffers(device_, &cai, &cmd);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    fn(cmd);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue_);
    vkFreeCommandBuffers(device_, pool_, 1, &cmd);
}

void VkPresenter::frame(const RecordFn& record) {
    if (!device_) return;
    if (resized_) {
        vkDeviceWaitIdle(device_);
        if (!create_swapchain()) { Sleep(16); return; }
        resized_ = false;
    }
    if (!swapchain_) return;

    double t0 = qpc_seconds();
    vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
    double t_fence = qpc_seconds();
    uint32_t index = 0;
    VkResult r = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX, acquired_, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { resized_ = true; return; }
    vkResetFences(device_, 1, &fence_);
    double t1 = qpc_seconds();

    vkResetCommandBuffer(cmd_, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd_, &bi);
    vk_image_barrier(cmd_, images_[index], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    current_image_ = images_[index];
    split_ = false;
    record(cmd_, views_[index], extent_);
    VkCommandBuffer cmd = cmd_;
    double t2 = qpc_seconds();
    bool capture = !capture_path_.empty();
    if (capture) {
        // Copy the finished image to a host-visible buffer
        if (capture_buffer_) {
            vkDestroyBuffer(device_, capture_buffer_, nullptr);
            vkFreeMemory(device_, capture_memory_, nullptr);
        }
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = VkDeviceSize(extent_.width) * extent_.height * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        vkCreateBuffer(device_, &bci, nullptr, &capture_buffer_);
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device_, capture_buffer_, &req);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        vkAllocateMemory(device_, &mai, nullptr, &capture_memory_);
        vkBindBufferMemory(device_, capture_buffer_, capture_memory_, 0);
        vk_image_barrier(cmd, images_[index], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {extent_.width, extent_.height, 1};
        vkCmdCopyImageToBuffer(cmd, images_[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, capture_buffer_, 1, &c);
        vk_image_barrier(cmd, images_[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    } else {
        vk_image_barrier(cmd, images_[index], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                         VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    vkEndCommandBuffer(cmd);

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &acquired_;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &rendered_[index];
    // (in two parts: this one also waits for the Metal work after the first)
    VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    VkSemaphore waits[2] = {acquired_, split_sem_};
    VkPipelineStageFlags stages[2] = {wait_stage, wait_stage};
    uint64_t values[3] = {0, split_wait_, 0};   // (binary semaphores: values ignored)
    if (split_) {
        si.waitSemaphoreCount = 2;
        si.pWaitSemaphores = waits;
        si.pWaitDstStageMask = stages;
        tsi.waitSemaphoreValueCount = 2;
        tsi.pWaitSemaphoreValues = values;
        tsi.signalSemaphoreValueCount = 1;
        tsi.pSignalSemaphoreValues = values + 2;
        si.pNext = &tsi;
    }
    vkQueueSubmit(queue_, 1, &si, fence_);

    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered_[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &index;
    VkPresentIdKHR pid{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
    uint64_t id = 0;
    if (present_wait_) {
        id = ++present_id_;
        pid.swapchainCount = 1;
        pid.pPresentIds = &id;
        pi.pNext = &pid;
    }
    r = vkQueuePresentKHR(queue_, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) resized_ = true;
    double t3 = qpc_seconds();
    timing_.gpu_wait += t1 - t0;
    timing_.record += t2 - t1;
    timing_.present += t3 - t2;
    timing_.frames++;
    last_ = {t_fence - t0, t1 - t_fence, t2 - t1, t3 - t2, id};
    if (capture) {
        vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
        void* data = nullptr;
        vkMapMemory(device_, capture_memory_, 0, VK_WHOLE_SIZE, 0, &data);
        if (FILE* f = fopen(capture_path_.c_str(), "wb")) {
            BITMAPFILEHEADER fh{};
            BITMAPINFOHEADER ih{};
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof(fh) + sizeof(ih);
            fh.bfSize = fh.bfOffBits + extent_.width * extent_.height * 4;
            ih.biSize = sizeof(ih);
            ih.biWidth = LONG(extent_.width);
            ih.biHeight = -LONG(extent_.height);   // top-down
            ih.biPlanes = 1;
            ih.biBitCount = 32;
            fwrite(&fh, sizeof(fh), 1, f);
            fwrite(&ih, sizeof(ih), 1, f);
            fwrite(data, 4, size_t(extent_.width) * extent_.height, f);   // BGRA swapchain = BMP order
            fclose(f);
        }
        vkUnmapMemory(device_, capture_memory_);
        capture_path_.clear();
    }
}

VkCommandBuffer VkPresenter::begin_prelude() {
    if (split_ || !cmd2_) return VK_NULL_HANDLE;
    vkResetCommandBuffer(cmd2_, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd2_, &bi);
    return cmd2_;
}

void VkPresenter::submit_prelude(VkSemaphore sem, uint64_t signal_value, uint64_t wait_value) {
    vkEndCommandBuffer(cmd2_);
    VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    tsi.signalSemaphoreValueCount = 1;
    tsi.pSignalSemaphoreValues = &signal_value;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.pNext = &tsi;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd2_;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &sem;
    vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE);
    split_ = true;
    split_sem_ = sem;
    split_wait_ = wait_value;
}

bool VkPresenter::wait_present(uint64_t id, uint64_t timeout_ns) {
    std::shared_lock<std::shared_mutex> lock(swapchain_mutex_);
    if (!present_wait_ || !swapchain_ || id < swapchain_first_id_) return false;
    VkResult r = vkWaitForPresentKHR(device_, swapchain_, id, timeout_ns);
    return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
}

double VkPresenter::limit_queue(int depth, uint64_t timeout_ns) {
    if (!present_wait_ || !swapchain_ || depth <= 0 || present_id_ < uint64_t(depth)) return 0;
    uint64_t id = present_id_ + 1 - uint64_t(depth);
    if (id < swapchain_first_id_ || vkWaitForPresentKHR(device_, swapchain_, id, timeout_ns) != VK_SUCCESS) return 0;
    return qpc_seconds();
}

void VkPresenter::shutdown() {
    restore_display();
    if (device_) {
        vkDeviceWaitIdle(device_);
        destroy_swapchain();
        if (fence_) vkDestroyFence(device_, fence_, nullptr);
        if (acquired_) vkDestroySemaphore(device_, acquired_, nullptr);
        for (VkSemaphore s : rendered_)
            if (s) vkDestroySemaphore(device_, s, nullptr);
        if (pool_) vkDestroyCommandPool(device_, pool_, nullptr);
        vkDestroyDevice(device_, nullptr);
        device_ = VK_NULL_HANDLE;
    }
    if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
    if (instance_) vkDestroyInstance(instance_, nullptr);
    surface_ = VK_NULL_HANDLE;
    instance_ = VK_NULL_HANDLE;
    if (hwnd_) {
        SDL_RemoveEventWatch(watch_events, nullptr);
        SDL_DestroyWindow(sdl(hwnd_));
        hwnd_ = nullptr;
    }
}
