// The window side: command line and settings, the Vulkan window, the
// presentation loop (2D composition, scene building, rendering, captures),
// and the menus. The emulator runs on its
// own thread in runtime.cpp; runtime.h is what this side uses of it.
// Also of this side: app_input.cpp (keyboard, mouse, gamepads, wheels),
// app_files.cpp (ROM loading, snapshots, captures) and settings_bridge.cpp
// (save/settings.ini <-> the command-line options), sharing app_internal.h
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <dwmapi.h>     // DwmGetCompositionTimingInfo
#include <mmsystem.h>   // timeBeginPeriod
#include <windowsx.h>   // GET_X_LPARAM

#include "disk_writer.h"
#include "game_hooks.h"
#include "game_ram.h"
#include "bindings.h"
#include "gamepad.h"
#include "inputs.h"
#include "options.h"
#include "ppc_rt.h"
#include "rom_zip.h"
#include "runtime.h"
#include "stats.h"
#include "wheel.h"
#ifndef _WIN32
#include "../platform/console_mode.h"
#endif
#include "../audio/sound_board.h"
#include "../ui/achievement_toast.h"
#include "../ui/frontend.h"
#include "../ui/menu_music.h"
#include "../video/pack2d.h"
#include "../video/r3d_dust.h"
#include "../video/r3d_renderer.h"
#include "../video/r3d_scene.h"
#include "../video/r3d_screen.h"
#include "../video/r3d_state.h"
#include "../video/sky_pack.h"
#include "../video/text_hd.h"
#include "../video/texture_pack.h"
#include "../video/tilegen.h"
#include "../video/ui_overlay.h"
#include "../video/vk_presenter.h"
#include "app_internal.h"
#include "settings_bridge.h"

Options g_opt;   // command line and menu settings (options.h)
int g_max_fps = 0;             // MAX FPS: 0 the monitor's refresh rate, -1 unlimited
bool g_restart = false;        // RESTART NOW: the game starts again once this one has closed
double g_window_resized_at = -1;   // when the window's inside last changed size (the pointer's hover waits)
bool g_background_fps = true;   // BACKGROUND FPS: 30 a second at most without the focus

// When the image being recorded will be on screen: with vsync the images go
// out once per refresh, evenly, while this thread wakes up for them at uneven
// moments (it waits for the GPU and the display, then builds the scene). The
// moment is the next vblank of the monitor, which Windows reports (DWM); if
// it does not, a clock that advances one refresh per image and follows the
// earliest wake-ups (never earlier than a vblank). Either way it moves on by
// whole refreshes, and starts again after a stall (a window drag, a slow frame).
struct DisplayClock {
    double at = 0, last = 0, period = 1.0 / 60;
    double tick() {
        double now = qpc_seconds();
        DWM_TIMING_INFO info{};
        info.cbSize = sizeof(info);
        if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &info)) && info.qpcRefreshPeriod > 0) {
            double f = double(g_qpf.QuadPart), vblank = double(info.qpcVBlank) / f;
            period = double(info.qpcRefreshPeriod) / f;
            double next = vblank + std::ceil((now - vblank) / period) * period;
            // One refresh per image unless one was really skipped
            at = at > 0 && next < at + 0.5 * period && next > at - 2 * period ? at + period : next;
            last = now;
            return at;
        }
        if (last > 0 && now - last < 0.1) period += 0.002 * (std::clamp(now - last, 1.0 / 500, 0.05) - period);
        last = now;
        if (at > 0 && std::abs(now - (at + period)) < 2 * period) {
            at += period;
            at += now < at ? now - at : 0.01 * (now - at);
        } else {
            at = now;
        }
        return at;
    }
};

// Debugging aid: LW_PACING=1 measures how evenly the interpolated motion
// runs. Every 5 s it prints, over the presents, the game time shown per
// present divided by the time between their moments on screen (1.00 =
// perfectly even; "dispersion" is its standard deviation) and the presents
// where the picture stood still or went back, and the same for the previous
// method (frames dated when the game finished them and placed at the moment
// the image is recorded, no delay for late frames)
static const bool g_pacing_log = getenv("LW_PACING") != nullptr;
static std::atomic<float> g_build_ms{0}, g_build_worst_ms{0};   // building the 3D scenes (out/slow.log)
static int g_tex_rows_second = 0;   // texture RAM rows uploaded this second (out/slow.log)

// Debugging aid: LW_FRAMELOG=path writes one line per present to that file
// (when the image was prepared, which game frames it shows, where the time
// went) and, with VK_KHR_present_wait, one per present when it reached the
// screen; the game thread adds one per game frame (runtime.cpp). Read with
// tools/frame_log.py
static FILE* g_frame_log = getenv("LW_FRAMELOG") ? fopen(getenv("LW_FRAMELOG"), "w") : nullptr;
static std::mutex g_frame_log_mutex;

void frame_log(const char* fmt, ...) {
    if (!g_frame_log) return;
    va_list args;
    va_start(args, fmt);
    std::lock_guard<std::mutex> lock(g_frame_log_mutex);
    vfprintf(g_frame_log, fmt, args);
    va_end(args);
}

static void pacing_sample(double now, double display, double shown, const R3DFrameState& built) {
    struct Method {
        double last_shown = 0, sum = 0, sum2 = 0;
        int n = 0, still = 0, back = 0;
        void add(double dt, double value) {
            if (last_shown != 0 && dt > 0) {
                double rate = (value - last_shown) / dt;
                if (std::abs(rate) < 4) {   // pauses and cuts are left out
                    sum += rate;
                    sum2 += rate * rate;
                    n++;
                    still += rate < 0.05;
                    back += rate < -0.05;
                }
            }
            last_shown = value;
        }
        void print(const char* name) {
            double mean = n ? sum / n : 0, dev = n ? std::sqrt(std::max(sum2 / n - mean * mean, 0.0)) : 0;
            printf("[pacing] %s: speed %.3f  dispersion %.3f  still %d  back %d  (%d presents)\n", name, mean, dev,
                   still, back, n);
            *this = Method{};
        }
    };
    static Method current, previous;
    static double last_display = 0, last_print = now, prev_flushed = 0, prev_time = 0;
    static double prev_period = 1 / 57.524, game_period = 1 / 57.524;
    static uint64_t prev_frame = 0;
    if (built.frame != prev_frame) {   // the previous method's frame period, from the finishing times
        if (prev_frame) {
            prev_period = std::clamp(built.flushed - prev_flushed, 1.0 / 240, 0.1);
            game_period = std::clamp(built.time - prev_time, 1.0 / 240, 0.1);
        }
        prev_frame = built.frame;
        prev_flushed = built.flushed;
        prev_time = built.time;
    }
    // Both shown as game time: the scenes themselves belong to their vblanks
    double t_old = std::clamp((now - built.flushed) / prev_period, 0.0, 1.0);
    double dt = display - last_display;
    current.add(dt, shown);
    previous.add(dt, built.time - game_period * (1 - t_old));
    last_display = display;
    if (now - last_print >= 5) {
        last_print = now;
        current.print("vblank  ");
        previous.print("previous");
        fflush(stdout);
    }
}

// save/settings.ini as it was read and the settings at launch (command-line
// options over it). A command-line option lasts only for that run: what it
// set is written back as the file had it, unless changed in the menu since
// (a test run with --volume 0 once silenced the game for good)
static FrontendSettings g_settings_file, g_settings_launch;
// The other experience's settings (Frontend::other) and whether ARCADE ORIGINAL
// runs: the file keeps PC EDITION's at the top and ARCADE ORIGINAL's in [arcade]
static const FrontendSettings* g_other_settings = nullptr;
static bool g_arcade_running = false;

static std::vector<std::pair<std::string, std::string>> settings_lines(const FrontendSettings& s, bool section) {
    std::vector<std::pair<std::string, std::string>> lines;
    std::string text = s.text(section);
    size_t p = 0;
    while (p < text.size()) {
        size_t end = text.find('\n', p);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(p, end - p);
        size_t eq = line.find(" = ");
        lines.emplace_back(eq == std::string::npos ? line : line.substr(0, eq), line);
        p = end + 1;
    }
    return lines;
}

static void save_settings(const FrontendSettings& s) {
    const bool sec = g_arcade_running;   // the running experience's lines go in [arcade]
    auto now = settings_lines(s, sec), file = settings_lines(g_settings_file, sec), launch = settings_lines(g_settings_launch, sec);
    auto find = [](const auto& lines, const std::string& key) -> const std::string* {
        for (const auto& l : lines) if (l.first == key) return &l.second;
        return nullptr;
    };
    std::string out;
    for (const auto& l : now) {
        const std::string *f = find(file, l.first), *at_launch = find(launch, l.first);
        bool from_command_line = f && at_launch && *f != *at_launch;
        out += (from_command_line && l.second == *at_launch ? *f : l.second) + "\n";
    }
    if (!sec) {
        if (g_other_settings) out += "[arcade]\n" + g_other_settings->text(true);
    } else {   // PC EDITION's at the top, with the keys of the whole game as they are now
        FrontendSettings top = g_other_settings ? *g_other_settings : s;
        top.experience = s.experience;
        top.telemetry = s.telemetry;
        top.telemetry_port = s.telemetry_port;
        top.telemetry_format = s.telemetry_format;
        out = top.text(false) + "[arcade]\n" + out;
    }
    if (FILE* fp = fopen("save/settings.ini", "w")) {
        fputs(out.c_str(), fp);
        fclose(fp);
    }
}

// The first run (no anti-aliasing in save/settings.ini yet) picks it for the
// GPU and the screen instead of MSAA 4x for everyone: with all the ray tracing
// on, MSAA 4x does not fit in a 120 Hz refresh at 4K even on an RTX 5090 (the
// 3D pass alone took 8 to 10 ms there, twice what it takes with DLAA; GitHub
// issue 14), and that was the game's first impression at that size. On an
// NVIDIA card DLSS is asked for: DLAA, or DLSS QUALITY on a screen larger than
// 1440p (the game starts in a window, but full screen is the screen's size).
// A card or a build without DLSS falls back to MSAA as it always did.
static bool nvidia_card() {
    DISPLAY_DEVICEA d{};
    d.cb = sizeof(d);
    for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &d, 0); i++)
        if (strstr(d.DeviceString, "NVIDIA")) return true;
    return false;
}

// The height in pixels of the screen the window is on (0: not known)
// (debugging aid: SR2_SCREEN_HEIGHT=2160 stands for a screen of that height)
static int screen_height(HWND hwnd) {
    if (const char* e = getenv("SR2_SCREEN_HEIGHT")) return atoi(e);
    MONITORINFOEXA mi{};
    mi.cbSize = sizeof(mi);
    DEVMODEA mode{};
    mode.dmSize = sizeof(mode);
    if (!GetMonitorInfoA(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi)) return 0;
    if (!EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &mode)) return 0;   // (real pixels, whatever the scaling)
    return int(std::min(mode.dmPelsWidth, mode.dmPelsHeight));   // (the shorter side: a screen turned upright too)
}

static std::atomic<bool> g_terminal_prompt{false};   // started from a terminal, nothing redirected: its prompt to bring back

// The game is a windowed program (no console window of its own). Started from
// a terminal, its log goes to that terminal; redirected to a file or a pipe
// (the tests), it goes there as it always did
static void attach_parent_console() {
    auto valid = [](DWORD which) {
        HANDLE h = GetStdHandle(which);
        return h != nullptr && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN;
    };
    bool out_ok = valid(STD_OUTPUT_HANDLE), err_ok = valid(STD_ERROR_HANDLE);
    if (out_ok && err_ok) return;
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;   // double click: no console at all
    if (!out_ok) freopen("CONOUT$", "w", stdout);
    if (!err_ok) freopen("CONOUT$", "w", stderr);
    g_terminal_prompt = !out_ok && !err_ok;   // (something redirected: a script's run, left as it is)
    atexit(console_prompt);                   // the ways out of main() that return
}

// A terminal does not wait for a windowed program: its prompt came back as the
// game started and the log was written after it, so when the game ended the
// terminal looked busy until Enter was pressed. The game presses it: an Enter
// in the terminal's input, and the terminal draws its prompt again
void console_prompt() {
    if (!g_terminal_prompt.exchange(false)) return;
    fflush(stdout);
    HANDLE in = CreateFileA("CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                            nullptr);
    if (in == INVALID_HANDLE_VALUE) return;
    INPUT_RECORD key[2]{};   // down and up
    for (int i = 0; i < 2; i++) {
        key[i].EventType = KEY_EVENT;
        KEY_EVENT_RECORD& k = key[i].Event.KeyEvent;
        k.bKeyDown = i == 0;
        k.wRepeatCount = 1;
        k.wVirtualKeyCode = VK_RETURN;
        k.wVirtualScanCode = WORD(MapVirtualKeyA(VK_RETURN, MAPVK_VK_TO_VSC));
        k.uChar.AsciiChar = '\r';
    }
    DWORD written = 0;
    WriteConsoleInputA(in, key, 2, &written);
    CloseHandle(in);
}

// The picture options of `o` on the renderer: at launch, and again whenever
// the menu changes a setting (SettingsChanged, once g_opt has the new values)
static void apply_picture_options(R3DRenderer& renderer, const Options& o) {
    renderer.set_max_aspect(o.max_aspect);
    renderer.set_pixel_aspect(o.pixel_aspect);
    // The 2D layers: xBR smoothing with the HD HUD, the ROM's own pixels without it
    renderer.set_smooth_2d(!o.pixel_2d && !o.classic_hud);
    renderer.set_hud_edges(!o.hud_centre);
    renderer.set_distance_haze(o.haze);
    renderer.set_bloom(o.bloom);
    renderer.set_picture(o.saturation, o.gamma);
    renderer.set_ambient_occlusion(o.ao);
    renderer.set_sun(o.sun);
    renderer.set_shadows(o.shadows ? 1.0f : 0.0f);
    renderer.set_car_light(o.car_probes, o.car_shadows);
    renderer.set_ray_tracing(o.ray_tracing);
    renderer.set_soft_particles(o.soft);
    renderer.set_hdr(o.hdr);
    renderer.set_reflections(o.reflections);
    renderer.set_global_illumination(o.gi);
    r3d_set_sr2_dust(o.dust);
#ifdef __APPLE__
    static const float LEVELS[4] = {0.0f, 0.25f, 0.5f, 1.0f};   // LOW, MEDIUM (as before), HIGH
    renderer.set_sharpen(o.sharpen ? LEVELS[std::clamp(o.sharpen_level, 1, 3)] : 0.0f);
#else
    renderer.set_sharpen(o.sharpen ? 0.5f : 0.0f);
#endif
}

int main(int argc, char** argv) {
#ifndef _WIN32
    console_app_folder_setup();   // run from SegaRally2.app: into its folder of files
#endif
    attach_parent_console();
    setvbuf(stdout, nullptr, _IONBF, 0);   // keep logs even if the process dies
    // The menus (and the settings they save) are left out of test runs, so
    // those always start from the same defaults
    g_opt.menu = !options_disable_menu(argc, argv);
    FrontendSettings ini, other_ini;   // the experience to run, the other one (EXPERIENCE)
    bool aa_auto = false;   // the first run: the anti-aliasing chosen for the GPU and the screen (nvidia_card above)
    if (g_opt.menu) {   // save/settings.ini, written by the options menu; command-line options win
        ini.load("save/settings.ini");
        // ARCADE ORIGINAL's own settings: its section, over the arcade's defaults
        FrontendSettings arcade_ini = ini.arcade_defaults();
        arcade_ini.load("save/settings.ini", "arcade");
        if (ini.experience == 1) {
            other_ini = ini;
            ini = arcade_ini;
            printf("[experience] ARCADE ORIGINAL\n");
        } else other_ini = arcade_ini;
        aa_auto = !ini.aa_saved && nvidia_card();
        if (aa_auto) ini.aa = 1;   // DLAA; DLSS QUALITY or FXAA once the screen and the GPU are known
        else if (!ini.aa_saved) ini.aa = 7;   // no DLSS on other cards: FXAA, cheap (MSAA 4x cost old cards a lot)
        options_from_settings(g_opt, ini);
        g_pad_rumble = ini.vibration;
        g_trigger_share = ini.trigger_rumble / 100.0f;
    }
    int exit_code = 0;
    if (!parse_options(g_opt, argc, argv, nullptr, exit_code)) return exit_code;
    for (int i = 1; i < argc; i++)   // chosen on the command line instead
        if (strcmp(argv[i], "--aa") == 0 || strcmp(argv[i], "--msaa") == 0) aa_auto = false;
#ifdef __APPLE__
    // UPSCALER and its QUALITY (settings.ini) for the renderer, which reads
    // SR2_METALFX*; set by hand they win. Ours are taken away once it has
    // started, so a RESTART NOW (a new process with this environment) reads the
    // file again
    bool mfx_env[2] = {false, false};
    if (g_opt.menu) {
        static const char* const PCT[4] = {"67", "75", "85", "100"};
        if ((mfx_env[0] = getenv("SR2_METALFX") == nullptr))
            setenv("SR2_METALFX", ini.upscaler == 0 ? "0" : PCT[std::clamp(ini.upscale_quality, 0, ini.upscaler == 2 ? 3 : 2)], 1);
        if ((mfx_env[1] = getenv("SR2_METALFX_TEMPORAL") == nullptr))
            setenv("SR2_METALFX_TEMPORAL", ini.upscaler == 2 ? "1" : "0", 1);
    }
#endif
    // What the options set outside the struct: emulation globals and the controls
    g_data_dir = g_opt.data_dir;
    g_frame_limit = g_opt.frame_limit;
    for (const std::string& script : g_opt.auto_scripts) g_auto.parse(script);
    // Debugging aid: SR2_AUTO, as --auto but with the menu and the saved settings
    // (with SR2_DEBUG_JUMP: "gas+@1" drives a practice race of any course by itself)
    if (const char* script = getenv("SR2_AUTO")) g_auto.parse(script);
    if (g_opt.fixed_aim) g_inputs.steer = g_opt.aim_x;   // --aim: the wheel's raw ADC value at the start
    if (!g_opt.diff.empty()) {   // FN@FRAME
        const std::string& d = g_opt.diff;
        g_diff_fn = strtoul(d.c_str(), nullptr, 16);
        size_t at = d.find('@');
        if (at != std::string::npos) g_diff_frame = strtoull(d.c_str() + at + 1, nullptr, 10);
        g_trace_hits[g_diff_fn] = 0;
        g_trace_bits[(g_diff_fn >> 5) & 511] |= uint8_t(1 << ((g_diff_fn >> 2) & 7));
    }
    for (const std::string& list : g_opt.traces) {   // comma-separated: --trace 10F650,10D564
        size_t p = 0;
        while (p < list.size()) {
            uint32_t fn = strtoul(list.c_str() + p, nullptr, 16);
            g_trace_hits[fn] = 0;
            g_trace_bits[(fn >> 5) & 511] |= uint8_t(1 << ((fn >> 2) & 7));
            p = list.find(',', p);
            if (p == std::string::npos) break;
            p++;
        }
    }
    if (g_opt.headless && g_frame_limit == INT32_MAX) {
        g_frame_limit = 600;
    }
    g_collect_stats = g_frame_limit != INT32_MAX;   // report() prints them when the run ends
    printf("Sega Rally 2 Native (%s)\n", g_opt.headless ? "no window" : "Vulkan window, 3D + 2D");
    {
        std::vector<uint8_t> program, samples, dsb_program, dsb_mpeg;
        if (!load_game_rom(program, samples, dsb_program, dsb_mpeg)) return 1;
        // The menus' music: a tune of the music board (stream kMenuTrack,
        // channel kMenuChannel), decoded once from the ROM into data/ (not
        // distributed). The file name carries the choice, so a new one is decoded
        constexpr int kMenuTrack = 0, kMenuChannel = 0;
        char menu_wav[64];
        snprintf(menu_wav, sizeof menu_wav, "data/menu_title_%02d%c.wav", kMenuTrack, kMenuChannel ? 'R' : 'L');
        g_menu_music_path = menu_wav;
        if (g_opt.menu && !g_opt.headless && GetFileAttributesA(menu_wav) == INVALID_FILE_ATTRIBUTES)
            CreateDirectoryA("data", nullptr), Dsb2::extract_track(dsb_program, dsb_mpeg, kMenuTrack, kMenuChannel, menu_wav);
        if (!getenv("LW_NOSOUND")) {
            g_sound.init(std::move(program), std::move(samples), g_opt.headless ? nullptr : &g_audio);
            // The music board (DSB2): its own 68000 and the MPEG streams
            if (!getenv("SR2_NOMUSIC") && g_sound.init_dsb(std::move(dsb_program), std::move(dsb_mpeg)))
                printf("[sound] music board ready\n");
            else
                printf("[sound] no music board (dsb_program / dsb_mpeg missing)\n");
        }
        if (!g_opt.wav_path.empty()) g_sound.dump_wav(g_opt.wav_path.c_str());
        g_sound.set_volume(g_opt.volume);
        g_sound.set_music_gain(g_opt.music);
        Scsp::set_cubic(g_opt.cubic_samples);
        g_sound.set_rear_boost(g_opt.rear_boost);
        g_audio.set_speakers(AudioStream::Speakers(g_opt.speakers));
    }
    g_ram = static_cast<uint8_t*>(calloc(RAM_SIZE + 8, 1));
    CreateDirectoryA("save", nullptr);
    CreateDirectoryA("out", nullptr);   // dumps, screenshots, out/missing.txt
    g_eeprom.load("save/eeprom.bin", false);
    // Testing aid: SR2_STATS_TEST=1, records and achievements counted in scripted
    // runs too (--auto, --headless, SR2_POKE...); give them a save folder of their own
    static const bool stats_test = getenv("SR2_STATS_TEST") != nullptr;
    if (stats_test && g_opt.replay.empty()) stats_init();

    // The game code uses the original CPU's stack as memory and nests
    // many calls: run it on a thread with 512 MB of native stack.
    if (g_opt.headless) {
        HANDLE t = CreateThread(nullptr, 512u << 20, game_thread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        WaitForSingleObject(t, INFINITE);
        return 0;
    }

    // Window: the game runs on its own thread at real speed; this thread draws
    // the latest image at the monitor's refresh rate (vsync)
    VkPresenter presenter;
    // (no wider than 16:9 at first, whatever --aspect allows; debugging aid:
    // SR2_WINDOW=WxH, the window's inside that size, e.g. 2560x720 for a 32:9 view)
    int win_w = int(SCREEN_H * 2 * std::clamp(g_opt.max_aspect, 4.0f / 3.0f, 16.0f / 9.0f)), win_h = SCREEN_H * 2;
    if (const char* e = getenv("SR2_WINDOW")) sscanf(e, "%dx%d", &win_w, &win_h);
    if (!presenter.init("Sega Rally 2 Native by snicolast", win_w, win_h, g_opt.dlaa)) {
        fprintf(stderr, "Could not start Vulkan; try --headless\n");
        MessageBoxA(nullptr, "Could not start Vulkan. Update the graphics driver: the game needs Vulkan 1.3.",
                    "Sega Rally 2 Native", MB_OK | MB_ICONERROR);
        return 1;
    }
    printf("GPU: %s\n", presenter.device_name().c_str());
    if (aa_auto) g_opt.dlss = screen_height(presenter.hwnd()) > 1440 ? 1 : 0;   // DLSS QUALITY above 1440p
    g_pads.trigger_rumble = g_opt.trigger_rumble;
    g_pads.init();
    timeBeginPeriod(1);
    QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_start_time);
    g_realtime = !getenv("LW_FAST");   // debugging aid: a window at full speed
    // --replay on a folder (recorded with LW_FILM): its snapshots one after
    // another, each captured to out/film_out, so effects that depend on the
    // camera motion can be compared frame by frame
    std::vector<std::string> film;
    size_t film_pos = 0;
    DWORD replay_attr = g_opt.replay.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesA(g_opt.replay.c_str());
    if (replay_attr != INVALID_FILE_ATTRIBUTES && (replay_attr & FILE_ATTRIBUTE_DIRECTORY)) {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((g_opt.replay + "/*.bin").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do film.push_back(g_opt.replay + "/" + fd.cFileName);
            while (FindNextFileA(h, &fd));
            FindClose(h);
        }
        std::sort(film.begin(), film.end());
        if (film.empty()) {
            fprintf(stderr, "No snapshots in %s\n", g_opt.replay.c_str());
            return 1;
        }
        g_opt.replay = film[0];
        CreateDirectoryA("out/film_out", nullptr);
    }
    if (!g_opt.replay.empty()) {   // --replay: a frozen debug snapshot, the game does not run
        if (!load_snapshot(g_opt.replay.c_str())) {
            fprintf(stderr, "Could not read the snapshot %s\n", g_opt.replay.c_str());
            return 1;
        }
        printf("Snapshot %s (frame %llu)\n", g_opt.replay.c_str(), (unsigned long long)g_video_frame);
    } else {
        // Records and achievements: real games only, never the scripted or cheated test runs
        if (g_opt.menu && g_auto.events.empty() && !stats_test) {
            stats_init();
            backup_ram_load("save/backup.bin");   // the game's own records (RANKING, TOP 3)
        }
        g_audio.start();
        // the menu instead of the attract (runtime.cpp); ARCADE ORIGINAL: the game as it is, from its SEGA logo
        g_hold = g_opt.menu && !g_opt.arcade;
        g_skip_attract = g_opt.menu && g_auto.events.empty() && !g_opt.arcade;
        g_boot_skip = g_fast_idle = !g_opt.show_boot;
        g_sound.set_dsp_enabled(!g_boot_skip);
        g_sound.set_muted(g_boot_skip);
        CreateThread(nullptr, 512u << 20, game_thread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    }

    R3DRenderer renderer;
    if (!renderer.init(presenter, g_opt.supersample, g_opt.msaa, g_opt.aniso, g_opt.dlaa, g_opt.dlss, g_opt.dlss_model)) {
        fprintf(stderr, "Could not start the 3D renderer\n");
        MessageBoxA(nullptr,
                    "Could not start the 3D renderer: the graphics card or its driver lacks something the game needs. "
                    "Run SegaRally2.exe from a command prompt to see the details.",
                    "Sega Rally 2 Native", MB_OK | MB_ICONERROR);
        return 1;
    }
    // DLAA or DLSS asked for on a card without them (not an RTX): FXAA instead
    const bool dlss_failed = g_opt.dlaa && !renderer.dlaa_active();
    if (dlss_failed) g_opt.dlaa = false, g_opt.dlss = 0, g_opt.fxaa = true, g_opt.msaa = 1;
    renderer.set_fxaa(g_opt.fxaa);
#ifdef __APPLE__
    if (mfx_env[0]) unsetenv("SR2_METALFX");
    if (mfx_env[1]) unsetenv("SR2_METALFX_TEMPORAL");
#endif
    apply_picture_options(renderer, g_opt);
    if (g_opt.haze > 0) printf("[video] distance haze on (strength %.2f)\n", g_opt.haze);
    if (aa_auto) {   // what the first run got: the menu shows it, and saves it with the first setting changed
        ini.aa = g_opt.dlss ? 2 + g_opt.dlss : g_opt.dlaa ? 1 : g_opt.fxaa ? 7 : 0;
        printf("[video] first run: anti-aliasing chosen for this GPU and screen\n");
    }
    if (dlss_failed) printf("[video] DLAA/DLSS not available on %s: using FXAA\n", presenter.device_name().c_str());
    if (renderer.dlaa_active())
        printf("[video] antialiasing NVIDIA %s, anisotropic filtering %dx%s\n",
               !renderer.dlss_upscaling() ? "DLAA"
               : g_opt.dlss == 2          ? "DLSS BALANCED"
               : g_opt.dlss == 3          ? "DLSS PERFORMANCE"
               : g_opt.dlss == 4          ? "DLSS ULTRA PERFORMANCE"
                                          : "DLSS QUALITY",
               g_opt.aniso,
               g_opt.aniso > 0 ? " with mipmaps" : " (no mipmaps)");
    else if (renderer.fxaa())
        printf("[video] antialiasing FXAA, anisotropic filtering %dx%s\n", g_opt.aniso,
               g_opt.aniso > 0 ? " with mipmaps" : " (no mipmaps)");
    else
        printf("[video] antialiasing MSAA %dx, anisotropic filtering %dx%s\n", renderer.msaa_samples(), g_opt.aniso,
               g_opt.aniso > 0 ? " with mipmaps" : " (no mipmaps)");
    if (g_opt.light_gain != 1.0f) {
        renderer.set_light_gain(g_opt.light_gain);
        printf("[video] light x%.2f on the sun and the ambient light\n", g_opt.light_gain);
    }
    R3DSceneBuilder builder;
    builder.set_remove_letterbox(!g_opt.letterbox);
    TexturePack pack;
    // (save/clean_textures: the originals of the replaced textures, seen once and kept, so a car's livery
    // is recognised with the mud or snow the game blends into it; texture_pack.h)
    pack.init("textures", g_opt.dump_textures ? "out/textures" : "", "save/clean_textures");
    pack.set_max_slots(renderer.texture_slots());
    // HD LIVERIES off (classic_liveries): the cars keep the ROM's own textures;
    // the pack stays loaded so the option changes during a race (dumping keeps it on).
    // With the sun shadows, FOREST's road without the shadows painted into it (texture_pack.h)
    auto texture_pack = [&]() -> TexturePack* {
        pack.set_use_files(!g_opt.classic_liveries || g_opt.dump_textures);
        pack.set_unpaint_shadows(g_opt.shadows);
        return &pack;
    };
    // The race is on FOREST: the round (0x22CF48) is the course id + 6 x the kind, FOREST's id 1
    // (docs/game_ram.md); R3DSceneBuilder::set_forest
    auto forest_race = [] {
        uint32_t round = rd32(game_ram::G_ROUND);
        return round < 18 && round % 6 == 1;
    };
    builder.set_texture_pack(texture_pack(), &g_texture_ram);
    // 2D replacements: the foreground (GPU slots 1-191, textures/2d has 59
    // pictures) and the layers below the 3D image (192-247; the backdrops of
    // SkyPack use 248-255). More pictures than slots reuse the oldest (pack2d.h)
    Pack2D pack2d, pack2d_back;
    Pack2D::set_ram_reader([](uint32_t addr) { return rd32(addr); });   // their "when" lines
    pack2d.init("textures/2d", 1, 191);
    pack2d_back.init("textures/2d_back", 192, SkyPack::FIRST_SLOT - 1);
    static_assert(SkyPack::LAST_SLOT == Pack2D::MAX_SLOTS - 1, "the backdrops take the last slots");
    SkyPack sky;   // sky and other backdrops below the 3D image
    sky.init("textures/sky", g_opt.dump_textures ? "out/sky" : "");
    // Interpolation of the back layers (the sky): where each row's picture was
    // in the last two 2D frames composed, and the vblanks of the 2D frames
    // whose scroll is in sky_coords (the shift applies while the 3D goes
    // between the 3D frames of those same vblanks)
    std::vector<int32_t> back_rows(SCREEN_H * 3), back_rows_prev(SCREEN_H * 3, -1);
    uint64_t back_rows_frame = ~0ull, shift_from = ~0ull, shift_to = ~0ull, built_from = ~0ull;
    TextHD text;   // menus, captions and score drawn from vector fonts
    if ((g_opt.menu || !g_opt.classic_hud) && text.init("textures/text")) renderer.set_text_atlas(text);
    std::atomic<bool> capture_2d{false};   // F12 / --shot: the next 2D composition is saved
    // (debugging aid: LW_2D_CAPTURE=1 with --replay saves the snapshot's 2D layers to out/2d)
    if (!g_opt.replay.empty() && getenv("LW_2D_CAPTURE")) capture_2d = true;
    bool f12_was_down = false, f9_was_down = false;
    builder.set_vrom(g_vrom.data(), g_vrom.size());
    // SELECT COURSE's FOREST card (game_hooks.cpp): a copy of DESERT's card in
    // VROM no one uses, with the picture (the top two thirds) and the name
    // band (the bottom third) of res/forest/card.png in place of DESERT's,
    // texture words 04F00100 (256 x 128) and 02F80100 (256 x 64). Upside down
    // in texture RAM, as the card shows them: the file is upright. The track is
    // unfinished in the ROM: res/forest/prototype.png puts a PROTOTYPE badge
    // over the picture (kept apart from the card art)
    builder.set_own_models(SR2_OWN_VROM);
    builder.set_own_pictures(&pack);
    builder.own_texture(0x04F00100, {"res/forest/card.png", 0.0f, 2.0f / 3.0f, true, "res/forest/prototype.png"});
    builder.own_texture(0x02F80100, {"res/forest/card.png", 2.0f / 3.0f, 1.0f, true, "res/forest/prototype.png"});
    // The 2D layers of one vblank as the renderer takes them (compose_2d below)
    struct Layers2D {
        uint64_t frame = ~0ull;   // the vblank
        std::vector<uint8_t> vram = std::vector<uint8_t>(TILEGEN_SIZE);   // its layer memory
        std::vector<uint32_t> back = std::vector<uint32_t>(BACK_W * SCREEN_H),
                              front = std::vector<uint32_t>(SCREEN_W * SCREEN_H),
                              text_cells = std::vector<uint32_t>(TextHD::ROW_TEXELS * TextHD::ROWS),
                              sky_coords = std::vector<uint32_t>(TileGen::SKY_COORDS_W * TileGen::SKY_COORDS_H);
        std::vector<RgbaImage> overlays, sky_pictures;   // new pictures for the GPU slots
        bool hud_band = false;
        int hud_splits[3] = {0, 0, 0};   // Sega Rally 2's race HUD (R3DRenderer::set_sr2_hud_splits)
        bool hud_over_picture = false;   // ... its texts over a 2D picture that fills the screen (set_sr2_hud_over_picture)
        float overlay_brightness = 1;
        uint64_t shift_from = ~0ull, shift_to = ~0ull;   // the 2D frames of the back layers' shift
    };
    // A game frame made ready for the screen ahead of time: its 3D scene and
    // the 2D layers of its vblank (the preparation thread, below)
    struct Prepared {
        std::shared_ptr<const R3DFrameState> state;
        R3DScene scene;
        Layers2D layers;
        uint64_t serial = 0;
        double ready_at = 0;   // when it was ready
    };
    R3DScene own_scene;   // built on this thread (no interpolation)
    const R3DScene* scene = &own_scene;
    Layers2D own_layers;   // composed on this thread (no 3D, or no interpolation)
    const Layers2D* layers_shown = &own_layers;
    std::shared_ptr<Prepared> built_prep, layers_prep;   // the prepared frames in use (scene, 2D layers)
    std::shared_ptr<const R3DFrameState> built;
    double frame_period = 1.0 / 57.524;   // between the frame built and the one before
    // Interpolation timing: the last frame the game published, the time
    // between its last two frames and how late after its vblank a frame gets
    // here (the game's CPU time plus this loop's wait for it; follows the
    // latest frames, easing down slowly)
    std::shared_ptr<const R3DFrameState> seen;
    double next_period = 1.0 / 57.524, lateness = 0.004;
    double last_interval = 1.0 / 57.524;   // between the two frames seen before the latest
    DisplayClock display_clock;

    struct Snapshot2D {
        uint64_t frame = ~0ull;
        std::vector<uint8_t> vram = std::vector<uint8_t>(TILEGEN_SIZE);
    };
    std::array<Snapshot2D, 4> snaps;   // the 2D layers of the last vblanks (snaps_mutex)
    size_t newest_snap = 0;
    std::mutex snaps_mutex;
    // Copies the game's newest 2D layers into the ring if they are new; the
    // caller holds snaps_mutex
    auto poll_snapshots = [&] {
        std::lock_guard<std::mutex> lock(g_video_mutex);
        if (g_video_frame != snaps[newest_snap].frame && !g_boot_skip) {
            newest_snap = (newest_snap + 1) % snaps.size();
            snaps[newest_snap].frame = g_video_frame;
            memcpy(snaps[newest_snap].vram.data(), g_video_vram.data(), TILEGEN_SIZE);
        }
    };
    // Copies the newest 2D layers at or before that vblank into `out` (its
    // frame stays ~0 if there are none); takes snaps_mutex
    auto take_snapshot = [&](uint64_t up_to, Layers2D& out) {
        std::lock_guard<std::mutex> lock(snaps_mutex);
        poll_snapshots();
        const Snapshot2D* pick = nullptr;
        for (const Snapshot2D& s : snaps)
            if (s.frame != ~0ull && s.frame <= up_to && (!pick || s.frame > pick->frame)) pick = &s;
        out.frame = pick ? pick->frame : ~0ull;
        if (pick) memcpy(out.vram.data(), pick->vram.data(), TILEGEN_SIZE);
    };
    // Scratch layers of the 2D composition (compose_2d)
    std::vector<uint32_t> front_raw(SCREEN_W * SCREEN_H), front_raw_top(SCREEN_W * SCREEN_H),
        back_raw(SCREEN_W * SCREEN_H), back_raw_top(SCREEN_W * SCREEN_H), back_under(SCREEN_W * SCREEN_H),
        front_under(SCREEN_W * SCREEN_H);
    std::vector<uint16_t> tex_rows;
    uint64_t shown = ~0ull, presents = 0;
    double scene_total = 0;   // seconds of 2D composition and scene building since the last title
    ULONGLONG last_title = GetTickCount64();

    // PC front end: main menu at launch, pause menu on Esc
    Frontend frontend;
    // The menus are being driven with a gamepad: no mouse pointer until the mouse moves
    bool pad_in_menu = false;
    bool bind_pad_shown = false;   // OPTIONS > CONTROLS shows the gamepads' buttons (else the keyboard's keys)
    UiOverlay ui;
    std::vector<uint32_t> ui_pixels;
    float haze_strength = g_opt.haze > 0 ? g_opt.haze : 1;
    float ao_strength = g_opt.ao > 0 ? g_opt.ao : 1;
    if (g_opt.menu) {
        if (!frontend.init("third_party/fonts")) printf("[menu] fonts missing: using the Windows ones\n");
        if (!ui.init(presenter)) g_opt.menu = false;
        frontend.pause_blur = g_opt.menu && ui.can_freeze() && !getenv("SR2_PAUSE_DARK");   // SR2_PAUSE_DARK=1: the old nearly black shade
        // The backdrop moves under the menus (on the GPU); SR2_MENU_STILL=1: the still picture
        if (g_opt.menu && !getenv("SR2_MENU_STILL")) {
            for (int slot = 0; slot < UiOverlay::BACKDROPS; slot++) {
                const uint32_t* px = nullptr;
                int w = 0, h = 0;
                frontend.backdrop_pixels(slot, px, w, h);
                ui.set_backdrop(slot, px, uint32_t(w), uint32_t(h), 0.0f);   // the crop of backdrop_background()
            }
            frontend.set_motion(true);
        }
    }
    if (g_opt.menu) {
        FrontendSettings& s = frontend.settings;
        s = ini;   // all of save/settings.ini (the controls, the paths)...
        settings_from_options(s, g_opt);   // ...with the command-line options over it
        g_settings_file = ini;
        g_settings_launch = s;
        frontend.other = other_ini;
        frontend.arcade = g_arcade_running = g_opt.arcade;
        g_other_settings = &frontend.other;
        frontend.aa_at_launch = s.aa;
        frontend.rt_available = renderer.ray_tracing_available();
        // DLAA and DLSS in the menu only on a card that runs them (an RTX)
        frontend.dlss_available = renderer.dlaa_active() || (!dlss_failed && strstr(presenter.device_name().c_str(), "RTX"));
        frontend.resolutions = presenter.display_modes();
        if (s.res_w > 0 && !frontend.resolutions.empty()) {   // a size that is not one of the monitor's modes: the nearest
            auto best = frontend.resolutions[0];
            for (const auto& m : frontend.resolutions)
                if (std::abs(m.first - s.res_w) + std::abs(m.second - s.res_h) < std::abs(best.first - s.res_w) + std::abs(best.second - s.res_h))
                    best = m;
            if (best.first != s.res_w || best.second != s.res_h) {
                printf("[display] resolution %dx%d is not a mode of the monitor: %dx%d\n", s.res_w, s.res_h, best.first, best.second);
                s.res_w = best.first, s.res_h = best.second;
                save_settings(s);
            }
        }
        printf("[display] %zu resolutions\n", frontend.resolutions.size());
        frontend.scale_at_launch = s.render_scale;
#ifdef __APPLE__
        frontend.upscaler_at_launch = s.upscaler;
        frontend.quality_at_launch = s.upscale_quality;
#endif
        g_max_fps = s.max_fps;
        g_background_fps = s.background_fps;
        presenter.set_vsync(s.vsync);
#ifndef _WIN32
        if (console_mode() && s.display_mode == 0) s.display_mode = 1;   // the console mode: full screen (borderless)
#endif
        if (s.display_mode != 0 || (s.res_w > 0 && s.res_h > 0)) presenter.set_mode(s.display_mode, s.res_w, s.res_h);
        // the logo first (not when a debugging aid drives the menu)
        // ARCADE ORIGINAL: no logo, no main menu: the game from its SEGA logo
        if (g_opt.arcade) frontend.open(Frontend::Screen::None);
        else if (getenv("LW_MENU_KEYS") || getenv("LW_MENU_SHOT") || getenv("SR2_RESTARTED")) frontend.open(Frontend::Screen::Main);
        else frontend.open_splash();
        g_menu_open = !g_opt.arcade;
        presenter.input_hook = [&](UINT msg, WPARAM wp, LPARAM lp) -> bool {
            // A test run in the background (LW_BACKGROUND): the menus only take the scripted keys
            // (LW_MENU_KEYS...), not the wheel or the pointer of someone working over the window
            static const bool background = getenv("LW_BACKGROUND") != nullptr;
            if (background && msg != WM_KEYDOWN) return msg == WM_MOUSEMOVE || msg == WM_LBUTTONDOWN ||
                                                         msg == WM_RBUTTONDOWN || msg == WM_MOUSEWHEEL;
            int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
            if (!frontend.active()) {   // in the game: Esc pauses
                if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
                    frontend.open(Frontend::Screen::Pause);
                    g_menu_open = g_hold = true;
                    return true;
                }
                return false;
            }
            switch (msg) {
            case WM_KEYDOWN:
                // CONTROLS waiting for a key: not the one that chose the row, still held and repeating
                if (frontend.bind_keys && (lp & 0x40000000)) return true;
                pad_in_menu = false;   // the keyboard again: its keys in the key help
                return frontend.key(int(wp));
            case WM_MOUSEMOVE: {
                // Windows also sends it when nothing moved (a window or the
                // pointer changing): those neither bring the pointer back nor
                // take the highlight from the pad's choice
                // Compared on the screen: a window resized or moved under a still
                // pointer (RESOLUTION, MODE) puts it over another row without the
                // player moving it; and none taken for a moment after a resize
                static int last_x = INT_MIN, last_y = INT_MIN;
                POINT screen{x, y};
                ClientToScreen(presenter.hwnd(), &screen);
                bool moved = screen.x != last_x || screen.y != last_y;
                last_x = screen.x, last_y = screen.y;
                if (!moved || qpc_seconds() - g_window_resized_at < 0.3) return true;
                pad_in_menu = false;
                frontend.mouse_move(x, y);
                return true;
            }
            case WM_LBUTTONDOWN: frontend.click(x, y); return true;
            case WM_RBUTTONDOWN: frontend.key(VK_ESCAPE); return true;   // right button: back
            case WM_MOUSEWHEEL: {
                POINT p{x, y};   // screen coordinates for this one
                ScreenToClient(presenter.hwnd(), &p);
                frontend.wheel(p.x, p.y, GET_WHEEL_DELTA_WPARAM(wp));
                return true;
            }
            }
            return false;
        };
    }
    // The game runs on unseen and muted, at full speed, to SELECT GAME (runtime.cpp,
    // arcade_entry_frame; 1: from wherever it is, 3: the game on is ended first)
    auto run_unseen = [](int entry) {
        g_arcade_entry = entry;
        g_boot_skip = g_fast_idle = true;
        g_sound.set_dsp_enabled(false);
        g_sound.set_muted(true);
    };
    auto close_menu = [&] {
        frontend.open(Frontend::Screen::None);
        ui.hide();
        g_menu_open = g_hold = false;
    };

    // With the menu the game runs on to SELECT GAME behind it once booted (1 =
    // still to start that run), so PLAY shows it at once
    int arcade_join = g_opt.menu && !g_opt.arcade ? 1 : 0;
    bool arcade_entered = false;
    bool play_waits = false;   // PLAY pressed while the game still gets to SELECT GAME
    bool debug_waits = false;  // ...for DEBUG's race
    bool debug_given_up = false;   // DEBUG's LOADING given up: its race starts behind the menu, then the game goes back

    // Achievement notices, over the game and under the menus
    AchievementToast toast;
    UiOverlay toast_layer;
    std::vector<uint32_t> toast_pixels;
    bool toast_shown = toast.init("third_party/fonts") && toast_layer.init(presenter);
    toast.set_volume(g_opt.volume);

    // Composes the 2D layers of a vblank (out.frame, its layer memory in
    // out.vram) for the renderer. One composition at a time (prep_mutex): the
    // 2D packs and the back layers' scroll keep state between them
    auto compose_2d = [&](Layers2D& out) {
        // HD HUD off (classic_hud): the ROM's own letters and pictures, no
        // vector text and no 2D replacements (the race HUD's dials, gear box,
        // co-driver signs and countdown)
        const bool hd_hud = !g_opt.classic_hud;
        const TextHD* hd_text = hd_hud ? &text : nullptr;
        if (!hd_text) std::fill(out.text_cells.begin(), out.text_cells.end(), 0u);
        bool capture = capture_2d.exchange(false);
        if (capture) sky.capture();   // F12 also saves the backdrops, for textures/sky
        bool sky_on = sky.active();
        // Raw layers for recognising the 2D replacements (and for F12)
        bool raw_front = !pack2d.empty() || capture, raw_back = !pack2d_back.empty() || capture;
        TileGen::compose(out.vram.data(),
                         {.back = out.back.data(),
                          .front = out.front.data(),
                          .front_raw = raw_front ? front_raw.data() : nullptr,
                          .front_raw_top = raw_front ? front_raw_top.data() : nullptr,
                          .front_under = raw_front ? front_under.data() : nullptr,
                          .back_raw = raw_back ? back_raw.data() : nullptr,
                          .back_raw_top = raw_back ? back_raw_top.data() : nullptr,
                          .back_under = raw_back ? back_under.data() : nullptr,
                          .text_cells = out.text_cells.data(),
                          .sky_coords = sky_on ? out.sky_coords.data() : nullptr,
                          .back_rows = back_rows.data()},
                         hd_text, sky_on ? &sky : nullptr);
        // How far each row of the back layers scrolled since the previous
        // 2D frame composed, for drawing them in between (renderer.set_back_shift)
        {
            uint32_t* shift_row = &out.sky_coords[(SCREEN_H + 1) * TileGen::SKY_COORDS_W];
            for (int y = 0; y < SCREEN_H; y++) {
                const int32_t* now_row = &back_rows[3 * y];
                const int32_t* was = &back_rows_prev[3 * y];
                int dx = ((now_row[1] - was[1] + 256) & 511) - 256, dy = ((now_row[2] - was[2] + 256) & 511) - 256;
                bool known = now_row[0] >= 0 && now_row[0] == was[0] && std::abs(dx) < 100 && std::abs(dy) < 100;
                shift_row[y] = known ? 0xFF000000u | 0xFFu | uint32_t(dx + 128) << 16 | uint32_t(dy + 128) << 8 : 0;
            }
            out.shift_from = back_rows_frame;
            out.shift_to = back_rows_frame = out.frame;
            back_rows_prev.swap(back_rows);
        }
        out.sky_pictures = sky.take_new_images();
        if (capture) {   // F12 or --shot: capture for tools/make_2d_replacement.py
            CreateDirectoryA("out/2d", nullptr);
            std::string path = "out/2d/capture_" + std::to_string(out.frame);
            Pack2D::save_capture(front_raw.data(), path);
            Pack2D::save_capture(front_raw_top.data(), path + "_layer_a");   // only the texts' layers
            Pack2D::save_capture(back_raw.data(), path + "_back");          // the layers below the 3D image
            Pack2D::save_capture(back_raw_top.data(), path + "_back_layer_a");
            printf("2D layer saved to %s.png\n", path.c_str());
        }
        {
            // Sega Rally 2's race HUD (to the window's corners, compose.frag):
            // where each band splits, an empty column between the corner's
            // group and the middle. Between the times and the time left on
            // top, between the time left (and the co-driver's arrow) and the
            // position; below, between the speed and the car's name. None
            // found (a message across it): that band stays as it is
            // (a pixel shows: in the foreground, or in a cell of high-resolution
            // text, which is left out of the foreground)
            auto shows = [&](int x, int y) {
                return (out.front[y * SCREEN_W + x] >> 24) != 0 ||
                       (out.text_cells[(y / 8) * TextHD::ROW_TEXELS + (x / 8) * TextHD::CELL_TEXELS] >> 24) != 0;
            };
            auto empty = [&](int x, int y0, int y1) {
                for (int y = y0; y < y1; y++)
                    if (shows(x, y)) return false;
                return true;
            };
            auto first_empty = [&](int x0, int x1, int y0, int y1) {
                for (int x = x0; x <= x1; x++)
                    if (empty(x, y0, y1)) return x;
                return 0;
            };
            auto last_empty = [&](int x0, int x1, int y0, int y1) {
                for (int x = x1; x >= x0; x--)
                    if (empty(x, y0, y1)) return x;
                return 0;
            };
            const int left = R3DRenderer::SR2_HUD_LEFT_ROWS, top = R3DRenderer::SR2_HUD_TOP_ROWS,
                      bottom = R3DRenderer::SR2_HUD_BOTTOM_ROW;
            // Only with the race HUD's TOTAL TIME and POSITION labels in place
            // (rows 19-28): not the results after it (RETIRED, the stages' list)
            auto lit_at = [&](int x0, int x1, int y0, int y1) {
                int n = 0;
                for (int y = y0; y < y1; y++)
                    for (int x = x0; x < x1; x++) n += shows(x, y);
                return n;
            };
            bool race_hud = lit_at(16, 120, 18, 30) > 150 && lit_at(370, 480, 18, 30) > 150;
            // The alternate race HUD (VIEW held while the stage loads): POSITION,
            // TOTAL TIME and LAP TIME in one column at the top left, nothing at
            // the top right or in the middle, and the time left over PASSING /
            // DIFFERENCE at the bottom right (their first letters, left of where
            // the standard HUD's car name starts). Its groups go to the corners
            // through the same splits
            race_hud = race_hud || (lit_at(16, 120, 18, 30) > 150 && lit_at(16, 120, 40, 50) > 150 &&
                                    lit_at(370, 480, 18, 30) < 20 && lit_at(150, 350, 0, 60) < 20 &&
                                    lit_at(356, 389, 350, 368) > 150);
            // Its labels as high-resolution text (the text cells), which the
            // stage's START!! card does not have: with no game world in the
            // scene, the moment before the race appears
            // (R3DRenderer::sr2_between_screens)
            auto text_at = [&](int x0, int x1, int y0, int y1) {
                int n = 0;
                for (int y = y0; y < y1; y++)
                    for (int x = x0; x < x1; x++)
                        n += (out.text_cells[(y / 8) * TextHD::ROW_TEXELS + (x / 8) * TextHD::CELL_TEXELS] >> 24) != 0;
                return n;
            };
            out.hud_over_picture = text_at(16, 120, 18, 30) > 150 && text_at(370, 480, 18, 30) > 150;
            out.hud_splits[0] = race_hud ? first_empty(138, 214, 0, left) : 0;   // (practice's laps reach x 135)
            out.hud_splits[1] = race_hud ? last_empty(282, 362, 0, top) : 0;
            out.hud_splits[2] = race_hud ? first_empty(232, 384, bottom, SCREEN_H) : 0;
            out.hud_band = out.hud_splits[0] || out.hud_splits[1] || out.hud_splits[2];
        }
        int offset[3];
        TileGen::front_offset(out.vram.data(), offset);
        if (hd_hud && !pack2d.empty())
            pack2d.apply(out.front.data(), SCREEN_W, front_raw.data(), front_raw_top.data(), out.text_cells.data(),
                         false, front_under.data(), out.back.data() + BACK_MARGIN, BACK_W);
        if (hd_hud && !pack2d_back.empty())
            pack2d_back.apply(out.back.data() + BACK_MARGIN, BACK_W, back_raw.data(), back_raw_top.data(),
                              out.text_cells.data(), true, back_under.data());
        out.overlay_brightness = float(offset[0] + offset[1] + offset[2]) / (3 * 255.0f);
        out.overlays = pack2d.take_new_images();
        for (auto& img : pack2d_back.take_new_images()) out.overlays.push_back(std::move(img));
    };
    // Hands composed 2D layers to the renderer (their new pictures go separately)
    auto apply_2d = [&](const Layers2D& l) {
        renderer.set_sky_coords(l.sky_coords.data());
        renderer.set_hud_band(l.hud_band);
        renderer.set_sr2_hud_splits(l.hud_splits);
        renderer.set_sr2_hud_over_picture(l.hud_over_picture);
        renderer.set_overlay_brightness(l.overlay_brightness);
        renderer.set_text_cells(l.text_cells.data());
        renderer.set_layers(l.back.data(), l.front.data());
        shift_from = l.shift_from;
        shift_to = l.shift_to;
        shown = l.frame;
        layers_shown = &l;
    };

    // Preparation thread: each new game frame is made ready (with either
    // MOTION setting; not for replays and --shot) as soon as the game finishes it, its 3D scene and its 2D layers
    // side by side, so this thread only draws and keeps up with every
    // refresh (the two took ~14 ms here, more than a refresh at 120 Hz, and
    // the images went out unevenly). The interpolation delay follows when
    // the frames are ready (lateness), so it includes this work
    std::mutex prep_mutex;    // one composition and one scene build at a time
    std::mutex ready_mutex;   // ready_queue and ready_pictures
    // The frames made ready and not yet taken, in order. Each one is taken in
    // its turn: with only the newest kept, a frame was lost whenever the
    // picture ran more than a frame period behind the game (after any hitch,
    // such as the start of a stage, for the seconds the delay took to ease
    // down), and the motion went at half speed for two images and then jumped
    std::deque<std::shared_ptr<Prepared>> ready_queue;
    uint64_t taken_serial = 0;   // the last one taken
    // New pictures for the GPU slots, in order: handed over when their frame
    // (or a later one) is taken, also those of frames never taken
    struct NewPictures {
        uint64_t serial = 0;
        std::vector<RgbaImage> replacements, overlays, sky;
    };
    std::deque<NewPictures> ready_pictures;
    auto give_pictures = [&](uint64_t serial) {
        std::vector<NewPictures> due;
        {
            std::lock_guard<std::mutex> lock(ready_mutex);
            while (!ready_pictures.empty() && ready_pictures.front().serial <= serial) {
                due.push_back(std::move(ready_pictures.front()));
                ready_pictures.pop_front();
            }
        }
        for (NewPictures& n : due) {
            if (!n.replacements.empty()) renderer.add_replacements(n.replacements);
            if (!n.overlays.empty()) renderer.add_overlays(n.overlays);
            if (!n.sky.empty()) renderer.add_sky_pictures(n.sky);
        }
    };
    std::atomic<bool> prep_on{false}, prep_stop{false};
    std::atomic<uint64_t> prep_us{0}, prep_frames{0};   // its work, read once a second
    std::thread prep_thread([&] {
        std::vector<std::shared_ptr<Prepared>> pool;   // reused once nobody else holds them
        std::shared_ptr<const R3DFrameState> done;
        uint64_t serial = 0;
        while (!prep_stop) {
            std::shared_ptr<const R3DFrameState> state;
            {
                std::unique_lock<std::mutex> lock(g_r3d_mutex);
                g_r3d_cv.wait_for(lock, std::chrono::milliseconds(20),
                                  [&] { return prep_stop || (prep_on && g_r3d_latest != done); });
                state = g_r3d_latest;
            }
            if (!prep_on) done.reset();
            if (prep_stop || !prep_on || !state || state == done) continue;
            done = state;
            std::shared_ptr<Prepared> p;
            for (auto& q : pool)
                if (q.use_count() == 1) {
                    p = q;
                    break;
                }
            if (!p) pool.push_back(p = std::make_shared<Prepared>());
            p->state = state;
            p->serial = ++serial;
            NewPictures pictures;
            pictures.serial = p->serial;
            {
                std::lock_guard<std::mutex> lock(prep_mutex);
                take_snapshot(state->vblank, p->layers);   // the 2D layers of the frame's vblank
                std::future<void> layers;
                if (p->layers.frame != ~0ull)
                    layers = std::async(std::launch::async, [&] { compose_2d(p->layers); });
                double from = qpc_seconds();
                builder.set_fov_widened(g_wide_applied);
                builder.set_hide_blob_shadows(g_opt.shadows && g_opt.ray_tracing >= 1 && renderer.ray_tracing_available());
                builder.set_forest(forest_race(), g_opt.sun, g_opt.shadows);
                builder.set_texture_pack(texture_pack(), &g_texture_ram);
                builder.set_view_wide(g_opt.max_aspect > 4.0f / 3.0f + 0.01f ? std::max(1.0f, g_wide_view.load()) : 1.0f);
                builder.build(*state, p->scene);
                double built_at = qpc_seconds();
                pictures.replacements = pack.take_new_images();
                if (layers.valid()) layers.get();
                double took = qpc_seconds() - from;
                prep_us += uint64_t(took * 1e6);
                prep_frames++;
                g_build_ms = float(took * 1000);
                if (took * 1000 > g_build_worst_ms) g_build_worst_ms = float(took * 1000);
                const float* st = builder.stage_ms();
                frame_log("R %llu %.6f %.3f %.3f  nodes %.2f track %.2f screen %.2f pack %.2f pair %.2f smooth %.2f sync %.2f  polys %zu\n",
                          (unsigned long long)state->frame, qpc_seconds(), (built_at - from) * 1000, took * 1000, st[0],
                          st[1], st[2], st[3], st[4], st[5], st[6], p->scene.polygons);
                pictures.overlays.swap(p->layers.overlays);
                pictures.sky.swap(p->layers.sky_pictures);
                p->layers.overlays.clear();
                p->layers.sky_pictures.clear();
            }
            std::lock_guard<std::mutex> lock(ready_mutex);
            ready_pictures.push_back(std::move(pictures));
            p->ready_at = qpc_seconds();
            if (prep_on) {
                ready_queue.push_back(p);
                if (ready_queue.size() > 8) ready_queue.pop_front();   // (nobody is taking them)
            }
        }
    });
    // LW_FRAMELOG: a thread notes when each present reaches the screen
    std::atomic<uint64_t> presented_id{0};
    std::thread shown_waiter;
    if (g_frame_log && presenter.can_wait_present())
        shown_waiter = std::thread([&] {
            uint64_t next = 1;
            while (!prep_stop) {
                if (next > presented_id) {
                    Sleep(1);
                    continue;
                }
                if (presenter.wait_present(next, 100'000'000))
                    frame_log("S %llu %.6f\n", (unsigned long long)next, qpc_seconds());
                next++;
            }
        });
    // Both threads stop when the loop ends (and with this scope, however it ends)
    struct StopThreads {
        std::atomic<bool>& stop;
        std::thread &a, &b;
        void operator()() {
            stop = true;
            g_r3d_cv.notify_all();
            if (a.joinable()) a.join();
            if (b.joinable()) b.join();
        }
        ~StopThreads() { (*this)(); }
    } stop_threads{prep_stop, prep_thread, shown_waiter};

    // At most this many images wait for the screen (VK_KHR_present_wait): the
    // picture goes out that many refreshes after it is drawn (~17 ms at
    // 120 Hz) instead of after a full swapchain (~32 ms). When refreshes are
    // missed twice within 2 s (the GPU busier than usual), one more for 10 s.
    // Debugging aid: LW_QUEUE=N (0 = the whole swapchain)
    const int queue_depth = getenv("LW_QUEUE") ? atoi(getenv("LW_QUEUE")) : 2;
    int queue_extra = 0;
    double went_out = 0, last_miss = -100;
    // out/slow.log: what each image's turn of this loop went on, from one
    // present call to the next, in seconds (the longest of each second is
    // written there: which part of the loop a stutter came from)
    struct LoopParts {
        double total = 0;
        double wait = 0;        // for an earlier image to reach the screen (limit_queue)
        double window = 0;      // the window's messages
        double menu = 0;        // the menus and the achievement notice
        double input = 0;       // keyboard, pads and wheel...
        double vibration = 0;   // ...of which, the calls that drive their motors
        double scene = 0;       // 2D composition, the 3D scene, new pictures to the GPU
        double textures = 0;    // texture RAM rows to the GPU
        double gpu_wait = 0, acquire = 0, record = 0, present = 0;   // VkPresenter::LastFrame
    };
    LoopParts parts, worst_parts;
    double parts_from = 0;   // when the previous present call returned
    int parts_skip = 0;      // turns left out: a refresh skipped on purpose (the queue made shorter)
    bool refresh_paced = false;   // this loop goes round once per refresh (VSYNC, MOTION ORIGINAL or MAX FPS MONITOR, the focus)
    bool sync_locked = false;     // SYNC TO MONITOR pacing the game by the refreshes (runtime.h)
    for (;;) {
        {   // MAX FPS (with VSYNC in whole refreshes), never over the monitor's refresh rate
            // unless UNLIMITED without VSYNC (even when the driver has turned vsync off),
            // BACKGROUND FPS: 30 without the focus. Sleeps to the millisecond, then waits the rest
            static double due = 0;
            double period = std::clamp(display_clock.period, 1.0 / 500, 1.0 / 20);
            bool vsync = frontend.settings.vsync != 0 || !g_opt.menu;   // (ADAPTIVE too)
            double step = period;   // MONITOR, and MOTION ORIGINAL
            if (g_opt.interp && g_max_fps > 0)
                step = vsync ? period * std::max(1.0, std::round(1.0 / g_max_fps / period)) : std::max(1.0 / g_max_fps, 1.0 / 1000);
            else if (g_opt.interp && g_max_fps < 0 && !vsync)
                step = 0;   // UNLIMITED, chosen by the player
            if (g_background_fps && g_opt.menu && GetForegroundWindow() != presenter.hwnd()) step = std::max(step, 1.0 / 30);
            refresh_paced = vsync && step == period;
            // (dynamic resolution keeps the graphics card's time within that;
            // UNLIMITED: none to keep to, always the full size)
            renderer.set_gpu_budget(float(step * 1000.0));
            static const bool no_limit = getenv("LW_NO_LIMIT") != nullptr;   // debugging aid: without it (to compare)
            double now = qpc_seconds();
            if (!no_limit && step > 0 && due > 0 && due > now) {
                if (due - now > 0.002) Sleep(DWORD((due - now) * 1000) - 1);
                if (!vsync) while (qpc_seconds() < due) YieldProcessor();   // (without vsync nothing else paces it)
            }
            now = qpc_seconds();
            due = step <= 0 ? 0 : due > 0 && now - due < step ? std::max(due + step, now + 0.25 * step) : now + step;
        }
        double wait_from = qpc_seconds();
        {   // before the inputs are read
            int depth = queue_depth ? queue_depth + queue_extra : 0;
            double out = presenter.limit_queue(depth, 50'000'000);
            if (out > 0 && went_out > 0 && out - went_out > 1.5 * display_clock.period) {
                if (out - last_miss < 2 && !queue_extra) {
                    queue_extra = 1;
                    printf("[video] refreshes missed: %d images queued for a while\n", depth + 1);
                }
                last_miss = out;
            }
            bool shorten = queue_extra && out - last_miss > 10;
#ifdef __APPLE__
            // Only with room on the graphics card: near the refresh (MetalFX at
            // its NATIVE size on an M2 Pro) the shorter queue misses again, so
            // shortening (a refresh skipped) and missing came back every 10 s
            if (shorten && renderer.recent_gpu_ms() > 0.75 * display_clock.period * 1000) shorten = false, last_miss = out - 5;
#endif
            if (shorten) {
                queue_extra = 0;
                out = 0;   // the next wait skips a refresh: not a miss
                parts_skip = 2;
            }
            went_out = out;
        }
        {   // SYNC TO MONITOR: a game frame for each refresh, started as an image
            // reaches the screen, while the monitor runs within 1% of the arcade's
            // 57.524 Hz (a custom 57.5 Hz mode); otherwise the game keeps its own clock
            bool lock = g_opt.sync_monitor && refresh_paced && g_opt.replay.empty() &&
                        std::abs(1.0 / display_clock.period / 57.524 - 1.0) < 0.01;
            if (lock != sync_locked) {
                sync_locked = lock;
                g_sync_monitor = lock;
                printf("[video] sync to monitor: %s (%.3f Hz)\n", lock ? "on" : "off", 1.0 / display_clock.period);
            }
            if (lock) game_refresh_tick();
        }
        double window_from = qpc_seconds();
        if (!presenter.pump()) break;
#ifndef _WIN32
        if (console_mode() && console_quit_combo()) presenter.close();   // BACK + START held 3 s
#endif
        double loop_from = qpc_seconds();
        parts = LoopParts{};
        parts.wait = window_from - wait_from;
        parts.window = loop_from - window_from;
        // PLAY: straight to SELECT GAME. Once the game is past its boot it
        // runs on with nothing on screen, through the SEGA logo (which takes
        // no coin), while the coin and START go in for the player
        // (runtime.cpp, arcade_entry_frame)
        if (arcade_join && !g_boot_skip) {
            arcade_join = 0;
            arcade_entered = true;
            run_unseen(1);
        }
        // A game over: the main menu, while the game goes on to SELECT GAME
        // behind it instead of into the attract (runtime.cpp, attract_guard_frame)
        if (g_game_over_menu.exchange(false) && g_opt.menu) {
            arcade_join = 0;
            play_waits = debug_waits = false;
            frontend.starting = false;
            frontend.open(Frontend::Screen::Main);
            g_menu_open = g_hold = true;
        }
        // DEBUG given up during its LOADING: the game, now in the practice race
        // behind the main menu, over and back to SELECT GAME, as on QUIT TO MAIN
        // MENU (before PLAY's check below: a PLAY pressed since waits for it)
        if (debug_given_up && !arcade_join && !g_arcade_entry && !g_boot_skip) {
            debug_given_up = false;
            run_unseen(3);
        }
        g_debug_freeze_time = frontend.debug_time_frozen;   // DEBUG: TIME INFINITE
        {   // SR2_AUTOPLAY: PLAY pressed by itself once the game is ready behind the menu (testing)
            static bool autoplay = getenv("SR2_AUTOPLAY") != nullptr;
            static double quit_at = -1;   // SR2_AUTOQUIT=S: QUIT TO MAIN MENU S seconds after that
            if (autoplay && g_menu_open && !arcade_join && !g_arcade_entry && !g_boot_skip) {
                autoplay = false;
                close_menu();
                if (const char* q = getenv("SR2_AUTOQUIT"); q && *q) quit_at = qpc_seconds() + atof(q);
            }
            // SR2_DEBUG_JUMP=COURSE,CAR,GEARS: DEBUG's race chosen by itself once the game is ready behind the menu (testing)
            static const char* jump = getenv("SR2_DEBUG_JUMP");
            if (jump && *jump && g_menu_open && !arcade_join && !g_arcade_entry && !g_boot_skip) {
                int course = 0, car = 0, gears = 0;
                sscanf(jump, "%d,%d,%d", &course, &car, &gears);
                frontend.debug_choice = (course & 7) | (car & 7) << 4 | (gears & 1) << 8;   // (course 4: FOREST)
                frontend.request(Frontend::Action::StartDebug);
                jump = nullptr;
                // (SR2_AUTOQUIT=S here too: QUIT TO MAIN MENU S seconds into the practice, then PLAY again)
                if (const char* q = getenv("SR2_AUTOQUIT"); q && *q) quit_at = qpc_seconds() + atof(q);
            }
            if (quit_at > 0 && qpc_seconds() >= quit_at) {
                quit_at = -1;
                frontend.open(Frontend::Screen::Pause);   // as Esc does, then QUIT TO MAIN MENU
                g_menu_open = g_hold = true;
                frontend.request(Frontend::Action::QuitToMenu);
                autoplay = true;   // and PLAY again once the game is back at SELECT GAME
                _putenv("SR2_AUTOQUIT=");
            }
        }
        if (play_waits && !arcade_join && !g_arcade_entry && !g_boot_skip) {
            play_waits = debug_waits = false;
            frontend.starting = false;
            close_menu();
        }
        {   // the window's inside and the desktop, for RESOLUTION
            RECT c, m = presenter.monitor_rect();
            GetClientRect(presenter.hwnd(), &c);
            int hz = int(std::lround(1.0 / std::max(display_clock.period, 1.0 / 1000)));
            if (c.right != frontend.client_w || c.bottom != frontend.client_h || m.right - m.left != frontend.desktop_w ||
                m.bottom - m.top != frontend.desktop_h || hz != frontend.refresh_hz) {
                if (c.right != frontend.client_w || c.bottom != frontend.client_h) g_window_resized_at = qpc_seconds();
                frontend.client_w = c.right, frontend.client_h = c.bottom;
                frontend.desktop_w = m.right - m.left, frontend.desktop_h = m.bottom - m.top;
                frontend.refresh_hz = hz;
                frontend.invalidate();
            }
            if (frontend.sync_locked != sync_locked) {   // (SYNC TO MONITOR's hint)
                frontend.sync_locked = sync_locked;
                frontend.invalidate();
            }
            // Debugging aid: LW_MENU_POINTER="sx,sy", a pointer resting there on the screen:
            // every refresh the move Windows reports for it (after a resize: over another row)
            static const char* rest = getenv("LW_MENU_POINTER");
            int sx, sy;
            if (rest && sscanf(rest, "%d,%d", &sx, &sy) == 2 && presenter.input_hook) {
                POINT p{sx, sy};
                ScreenToClient(presenter.hwnd(), &p);
                presenter.input_hook(WM_MOUSEMOVE, 0, MAKELPARAM(p.x, p.y));
            }
        }
        {   // the 3D view's width (widescreen culling and sight, runtime.cpp)
            RECT wrc;
            GetClientRect(presenter.hwnd(), &wrc);
            if (wrc.right > 0 && wrc.bottom > 0)
                g_wide_view = compute_layout(float(wrc.right), float(wrc.bottom), g_opt.max_aspect, g_opt.pixel_aspect).view_w / SCREEN_W;
        }
        if (toast_shown) {
            for (int i : stats_take_new_achievements())   // (ARCADE ORIGINAL: counted, not shown)
                if (!g_opt.arcade) toast.push(achievement_table()[size_t(i)].name, achievement_table()[size_t(i)].text);
            // The author's credit over the attract (seen with the menu off, --no-menu)
            toast.set_credit(L"PC port by snicolast", L"github.com/snicolast/SegaRally2Native",
                             g_in_attract && !g_menu_open && !g_boot_skip && !g_arcade_entry && !g_opt.arcade);
            RECT rc;
            GetClientRect(presenter.hwnd(), &rc);
            if (toast.draw(rc.right, rc.bottom, qpc_seconds(), toast_pixels))
                toast_layer.set_image(toast_pixels.data(), rc.right, rc.bottom);
        }
        if (g_opt.menu) {
            for (Frontend::Action a : frontend.take_actions()) {
                FrontendSettings& s = frontend.settings;
                switch (a) {
                case Frontend::Action::StartArcade:
                    if (!arcade_entered) arcade_join = 1;
                    // The menu stays until SELECT GAME is up behind it (the game
                    // runs there unseen, at full speed)
                    if (arcade_join || g_arcade_entry || g_boot_skip) {
                        play_waits = true;
                        frontend.starting = true;
                        frontend.invalidate();
                        break;
                    }
                    [[fallthrough]];
                case Frontend::Action::Resume:
                    close_menu();
                    break;
                case Frontend::Action::StartDebug:   // DEBUG: a practice race of a course with a car (runtime.cpp, debug_jump_frame)
                    g_debug_jump = frontend.debug_choice;
                    if (!arcade_entered) arcade_join = 1;
                    else if (!g_arcade_entry) run_unseen(3);   // at SELECT GAME: on from there; a game on: over, and on from SELECT GAME
                    play_waits = debug_waits = true;
                    frontend.starting = true;
                    frontend.invalidate();
                    break;
                case Frontend::Action::CancelPlay:
                    // Esc during LOADING: the main menu again. The game goes on
                    // to SELECT GAME behind it, its place under the menu, so the
                    // next PLAY starts at once (DEBUG: back from its race)
                    printf("[play] LOADING given up: back to the main menu\n");
                    if (debug_waits) debug_given_up = true;
                    play_waits = debug_waits = false;
                    frontend.starting = false;
                    frontend.open(Frontend::Screen::Main);
                    break;
                case Frontend::Action::QuitToMenu:   // the game over and back to SELECT GAME, unseen (runtime.cpp)
                    arcade_join = 0;
                    run_unseen(3);
                    frontend.open(Frontend::Screen::Main);
                    break;
                case Frontend::Action::Quit: presenter.close(); break;
                case Frontend::Action::WheelRow: wheel_row_input(frontend.wheel_row, frontend.wheel_dir); break;
                case Frontend::Action::WheelCancel: wheel_listen_cancel(); bind_listen_cancel(); break;
                case Frontend::Action::BindRow: bind_row_input(frontend.bind_row, bind_pad_shown); break;
                case Frontend::Action::BindKey: bind_take_key(frontend.bind_vk); break;
                case Frontend::Action::BindClear: bind_row_clear(frontend.bind_row, bind_pad_shown); break;
                case Frontend::Action::WheelChoose: wheel_prompt_choose(frontend.wheel_choice); break;
                case Frontend::Action::WheelClear: wheel_row_clear(frontend.wheel_row); break;
                case Frontend::Action::Restart:   // RESTART NOW: saved, closed as on QUIT, started again (end of main)
                    save_settings(s);
                    g_restart = true;
                    presenter.close();
                    break;
                case Frontend::Action::ToggleFullscreen: presenter.toggle_fullscreen(); break;
                case Frontend::Action::DisplayChanged:   // MODE, RESOLUTION: at once
                    presenter.set_mode(s.display_mode, s.res_w, s.res_h);
                    s.display_mode = presenter.mode();   // (a FULLSCREEN the monitor refused: BORDERLESS)
                    g_window_resized_at = qpc_seconds();   // (the pointer's hover waits: the rows moved under it)
                    s.fullscreen = s.display_mode != 0;
                    save_settings(s);
                    frontend.invalidate();
                    break;
                case Frontend::Action::SettingsChanged:
                    g_sound.set_volume(float(s.volume));
                    g_sound.set_music_gain(float(s.music));
                    toast.set_volume(float(s.volume));
                    Scsp::set_cubic(g_opt.cubic_samples = s.cubic_samples);
                    g_sound.set_rear_boost(g_opt.rear_boost = s.rear_boost);
                    g_audio.set_speakers(AudioStream::Speakers(g_opt.speakers = s.speakers));
                    // (haze and AO at the strength they started with: --haze / --ao, else 1)
                    g_opt.haze = s.haze ? haze_strength : 0;
                    g_opt.bloom = BLOOM_STRENGTH[s.bloom];
                    g_opt.ao = s.ao ? ao_strength : 0;
                    g_opt.sun = s.sun;
                    g_opt.shadows = s.shadows;
                    g_opt.car_probes = s.car_probes;
                    g_opt.car_shadows = s.car_shadows;
                    g_opt.ray_tracing = s.ray_tracing;
                    g_opt.soft = s.soft;
                    g_opt.hdr = s.hdr;
                    g_opt.reflections = s.reflections;
                    g_opt.gi = s.gi;
                    g_opt.dust = s.dust;
                    g_opt.object_distance = s.object_distance;   // the game thread's next frame (game_hooks.cpp)
                    g_opt.sharpen = s.sharpen;
#ifdef __APPLE__
                    g_opt.sharpen_level = s.sharpen_level;
#endif
                    if (g_opt.classic_hud != !s.hd_hud) {
                        g_opt.classic_hud = !s.hd_hud;
                        shown = ~0ull;   // compose the 2D layer again even while the game stands still
                    }
                    g_opt.classic_liveries = !s.hd_liveries;   // the scene builders pick it up with their next frame
                    if (!g_opt.arcade) {   // the race set-up: the game thread puts them in the operator settings
                        g_opt.difficulty = s.difficulty;
                        g_opt.game_mode = s.game_mode;
                        g_opt.default_view = s.default_view;
                        g_opt.speed_kmh = s.speed_kmh;
                    } else if (g_opt.free_play != int(s.free_play)) {   // ARCADE ORIGINAL's pause: FREE PLAY / COIN
                        g_opt.free_play = s.free_play;
                        g_restart_program = true;   // (from its SEGA logo, once in the attract: runtime.cpp)
                    }
                    // ASPECT, at once (the running experience's)
                    g_opt.max_aspect = FrontendSettings::aspect_ratio(s.aspect);
                    g_opt.pixel_aspect = FrontendSettings::pixel_aspect(s.aspect);
                    g_opt.hud_centre = s.aspect == 4 || s.hud_43;
                    g_opt.sync_monitor = s.sync_monitor;   // (SYNC TO MONITOR: MOTION ORIGINAL)
                    if (g_opt.interp != (s.smooth && !s.sync_monitor)) {
                        g_opt.interp = s.smooth && !s.sync_monitor;
                        renderer.set_interpolation(1.0f);   // the latest game frame as it is
                        renderer.set_back_shift(0.0f);
                    }
                    g_opt.saturation = s.saturation / 100.0f;
                    g_opt.gamma = s.gamma / 100.0f;
                    apply_picture_options(renderer, g_opt);
                    g_opt.telemetry = s.telemetry;   // (telemetry_frame opens or closes the socket at the next frame)
                    g_opt.telemetry_port = s.telemetry_port;
                    g_opt.telemetry_format = s.telemetry_format;
                    g_pad_rumble = s.vibration;
                    g_trigger_share = s.trigger_rumble / 100.0f;
                    g_max_fps = s.max_fps;
                    g_background_fps = s.background_fps;
                    presenter.set_vsync(s.vsync);
                    save_settings(s);
                    break;
                default: break;
                }
            }
            if (frontend.settings.fullscreen != presenter.fullscreen()) {   // also F11 / Alt+Enter
                frontend.settings.fullscreen = presenter.fullscreen();
                frontend.settings.display_mode = presenter.mode();
                save_settings(frontend.settings);
                frontend.invalidate();
            }
            // Debugging aid: LW_MENU_KEYS="40,13,27" presses those keys (one
            // every 10 presents; Esc in the game pauses; "cX/Y" clicks at window
            // pixel X,Y), then saves out/menu.bmp and quits
            static const char* menu_keys = getenv("LW_MENU_KEYS");
            static int menu_presents = 0;
            // LW_MENU_FILM="N,EVERY": after the keys, N window pictures EVERY
            // presents apart (out/menu_film/000.bmp...) in place of out/menu.bmp
            static const char* menu_film = getenv("LW_MENU_FILM");
            static int film_left = 0, film_every = 4, film_index = 0, film_wait = 0;
            // (LW_MENU_FILM_DIR: another folder for the pictures than out/menu_film)
            static const std::string film_dir = getenv("LW_MENU_FILM_DIR") ? getenv("LW_MENU_FILM_DIR") : "out/menu_film";
            static bool filming = false;
            // LW_MENU_FILM_NOW=1: filming from the first picture (the menu coming up), keys not waited for
            static bool film_now = getenv("LW_MENU_FILM_NOW") && menu_film &&
                                   sscanf(menu_film, "%d,%d", &film_left, &film_every) >= 1 && film_left > 0;
            if (film_now && !filming && film_index == 0) {
                film_every = std::max(film_every, 2);
                CreateDirectoryA(film_dir.c_str(), nullptr);
                filming = true;
                menu_keys = nullptr;
            }
            // LW_MENU_FILM_KEYS="30:13,75:40": while filming, those keys at those pictures
            static const char* film_keys = getenv("LW_MENU_FILM_KEYS");
            if (filming && ++film_wait % film_every == 0) {
                for (const char* k = film_keys; k && *k;) {
                    int at = 0, vk = 0, len = 0;
                    if (sscanf(k, "%d:%d%n", &at, &vk, &len) < 2) break;
                    if (at == film_index) {
                        if (frontend.active()) frontend.key(vk);
                        else if (vk == VK_ESCAPE) {   // the pause, as a player's Esc
                            frontend.open(Frontend::Screen::Pause);
                            g_menu_open = g_hold = true;
                        }
                    }
                    k += len;
                    if (*k == ',') k++;
                }
                char path[MAX_PATH];
                snprintf(path, sizeof(path), "%s/%03d.bmp", film_dir.c_str(), film_index++);
                presenter.capture_next(path);
                if (--film_left <= 0) {
                    filming = false;
                    presenter.close();
                }
            }
            if (menu_keys && ++menu_presents % 10 == 0) {
                if (*menu_keys == 'c') {
                    int cx = 0, cy = 0, len = 0;
                    sscanf(menu_keys, "c%d/%d%n", &cx, &cy, &len);
                    menu_keys += len;
                    if (*menu_keys == ',') menu_keys++;
                    frontend.click(cx, cy);
                } else if (*menu_keys) {
                    char* end = nullptr;
                    int vk = int(strtol(menu_keys, &end, 10));
                    menu_keys = *end == ',' ? end + 1 : end;
                    if (frontend.active()) frontend.key(vk);
                    else if (vk == VK_ESCAPE) {
                        frontend.open(Frontend::Screen::Pause);
                        g_menu_open = g_hold = true;
                    }
                } else if (menu_presents % 30 == 0) {
                    menu_keys = nullptr;
                    if (menu_film && sscanf(menu_film, "%d,%d", &film_left, &film_every) >= 1 && film_left > 0) {
                        film_every = std::max(film_every, 2);   // a capture needs the next present to finish
                        CreateDirectoryA(film_dir.c_str(), nullptr);
                        filming = true;
                    } else {
                        presenter.capture_next("out/menu.bmp");
                        presenter.close();
                    }
                }
            }
            static Frontend::Screen menu_was = Frontend::Screen::None;
            bool counts = frontend.screen() == Frontend::Screen::Records || frontend.screen() == Frontend::Screen::Main;
            if (counts && menu_was != frontend.screen()) {   // the records, and the main menu's achievements and best score
                frontend.records = stats_view();   // the game stands still while the menu is open
                frontend.invalidate();
            }
            menu_was = frontend.screen();
            if (!frontend.active()) pad_in_menu = false;   // a menu opened later starts with the mouse
            {   // the menus' music: over the backdrop, not over a paused game nor during the splash
                static MenuMusic& music = *new MenuMusic;   // never destroyed: the audio thread reads it to the end
                static bool music_tried = false;
                static double music_time = qpc_seconds();
                if (!music_tried) {
                    music_tried = true;
                    if (music.open())
                        g_audio.set_extra([](void* m, float* out, size_t frames, int channels, int rate) {
                            static_cast<MenuMusic*>(m)->mix(out, frames, channels, rate);
                        }, &music);
                }
                double t = qpc_seconds();
                music.update(frontend.active() && !frontend.over_game() && !frontend.splash() && !frontend.starting &&
                                 frontend.settings.menu_music,
                             frontend.settings.music, t - music_time);
                music_time = t;
            }
            presenter.set_cursor_visible(frontend.active() && !pad_in_menu && !frontend.splash());
            static const bool menu_pad = getenv("SR2_MENU_PAD") != nullptr;   // debugging aid: the gamepad's key help
            if (frontend.pad_prompts != (pad_in_menu || menu_pad)) {   // the key help shows the gamepad's buttons or the keys
                frontend.pad_prompts = pad_in_menu || menu_pad;
                frontend.invalidate();
            }
            {   // ...as a PlayStation pad's or an Xbox pad's (OPTIONS > CONTROLS > BUTTON PROMPTS; AUTO: the menu's pad)
                const int style = frontend.settings.button_prompts;
                const bool ps = style == 2 || (style == 0 && g_pads.menu_pad_playstation());
                if (frontend.pad_playstation != ps) {
                    frontend.pad_playstation = ps;
                    bind_set_playstation(ps);   // CONTROLS' rows and hints (bindings.cpp), read again below
                    frontend.invalidate();
                }
            }
            if (frontend.active()) {
                RECT rc;
                GetClientRect(presenter.hwnd(), &rc);
                double t0 = qpc_seconds();
                if (frontend.draw(rc.right, rc.bottom, ui_pixels)) {
                    ui.set_image(ui_pixels.data(), rc.right, rc.bottom);
                    double ms = (qpc_seconds() - t0) * 1000;
                    if (ms > 20) printf("[menu] slow redraw: %.0f ms\n", ms);
                    static const char* menu_shot = getenv("LW_MENU_SHOT");   // debugging aid: the menu picture
                    if (menu_shot) save_bmp(menu_shot, ui_pixels.data(), rc.right, rc.bottom);
                }
            }
            ui.set_motion(frontend.active() ? frontend.motion_backdrop() : -1);
            ui.set_freeze(frontend.active() && frontend.over_game() && frontend.pause_blur);
            {   // ARCADE ORIGINAL: while the program restarts (CREDIT changed) black, not its last picture
                static bool blank = false;
                bool want = g_opt.arcade && g_boot_skip && !frontend.active();
                if (want != blank) {
                    blank = want;
                    printf("[arcade] picture %s while the program starts\n", want ? "black" : "back");
                    RECT rc;
                    GetClientRect(presenter.hwnd(), &rc);
                    if (want && rc.right > 0 && rc.bottom > 0) {
                        std::vector<uint32_t> black(size_t(rc.right) * rc.bottom, 0xFF000000u);
                        ui.set_image(black.data(), uint32_t(rc.right), uint32_t(rc.bottom));
                    } else ui.hide();
                }
            }
        }
        double input_from = qpc_seconds();
        parts.menu = input_from - loop_from;
        g_vibration_seconds = 0;
        poll_keyboard(presenter.hwnd());
        bool pad_pause = poll_gamepads(presenter.hwnd());
        static std::string shown_wheel;   // the wheel the CONTROLS tab names ("" = none)
        const WheelState& wheel = wheel_state();
        std::string wheel_name = wheel.connected ? wheel.name : std::string();
        if (g_pads.changed() || wheel_name != shown_wheel) {   // the CONTROLS tab names the pads and the wheel
            shown_wheel = wheel_name;
            std::wstring names;
            for (int i = 0; i < Gamepads::MAX; i++) {
                const PadState& pad = g_pads.pad(i);
                if (!pad.connected) continue;
                names += (names.empty() ? L"" : L", ") + std::wstring(pad.name.begin(), pad.name.end());
            }
            if (!wheel_name.empty())
                names += (names.empty() ? L"" : L", ") + std::wstring(wheel_name.begin(), wheel_name.end());
            frontend.gamepads = names;
            frontend.invalidate();
        }
        {   // OPTIONS > WHEEL: its rows as wheel.cpp has them now (a control listening, a new setting)
            if (wheel_listening() && !frontend.active()) wheel_listen_cancel();
            if (bind_listening() && !frontend.active()) bind_listen_cancel();
            std::vector<Frontend::WheelLine> lines;
            auto wide = [](const std::string& t) {   // (Latin-1: the degree sign)
                std::wstring w;
                for (char c : t) w += wchar_t((unsigned char)c);
                return w;
            };
            for (const WheelRow& r : wheel_rows())
                lines.push_back({wide(r.group), wide(r.label), wide(r.value), wide(r.hint), r.fill, r.meter, r.live});
            bool live_moved = lines.size() != frontend.wheel_lines.size();
            for (size_t i = 0; !live_moved && i < lines.size(); i++)
                live_moved = std::fabs(lines[i].live - frontend.wheel_lines[i].live) > 0.01f;
            if (lines != frontend.wheel_lines || wheel_listening() != frontend.wheel_listening) {
                frontend.wheel_lines = lines;
                frontend.wheel_listening = wheel_listening();
                frontend.invalidate();
            } else if (live_moved) {   // only what the controls read now: redrawn where it shows
                frontend.wheel_lines = lines;
                if (frontend.showing_wheel()) frontend.invalidate();
            }
            // The window over the WHEEL tab (a control listening, WHEEL SETUP): redrawn
            // every frame while it is up, for its moving pictures
            WheelPrompt bp = bind_prompt();   // (CONTROLS waiting for a key or a button: the same window)
            WheelPrompt wp = bp.on ? bp : wheel_prompt();
            Frontend::WheelPromptView& view = frontend.wheel_prompt;
            if (wp.on || view.on) {
                Frontend::WheelPromptView v;
                v.on = wp.on;
                v.icon = int(wp.icon);
                v.kicker = wide(wp.kicker), v.title = wide(wp.title), v.action = wide(wp.action), v.hint = wide(wp.hint);
                v.glyph = wide(wp.glyph), v.moving = wide(wp.moving), v.done = wide(wp.done), v.note = wide(wp.note);
                v.gear = wp.gear, v.step = wp.step, v.steps = wp.steps;
                v.progress = wp.progress, v.time_left = wp.time_left, v.done_age = wp.done_age;
                for (const std::string& l : wp.lines) v.lines.push_back(wide(l));
                for (const std::string& c : wp.choices) v.choices.push_back(wide(c));
                v.cancel_button = wide(wp.cancel_button);
                if (v.title != view.title || v.action != view.action || v.choices != view.choices)
                    frontend.wheel_choice = 0;   // a new step: its first choice
                view = v;
                frontend.invalidate();
            }
            // The WHEEL tab's drawing follows the wheel and the pedals
            const WheelLive& lv = wheel_live();
            Frontend::WheelLive& live_shown = frontend.wheel_live;
            bool moved = lv.on != live_shown.on || lv.gear != live_shown.gear || std::fabs(lv.steer - live_shown.steer) > 0.004f ||
                         std::fabs(lv.gas - live_shown.gas) > 0.01f || std::fabs(lv.brake - live_shown.brake) > 0.01f ||
                         std::fabs(lv.handbrake - live_shown.handbrake) > 0.01f;
            if (moved) {
                live_shown = {lv.on, lv.steer, lv.gas, lv.brake, lv.handbrake, lv.gear};
                if (frontend.showing_wheel()) frontend.invalidate();
            }
        }
        if (frontend.active()) {   // OPTIONS > CONTROLS: the car's keys, or the gamepads' buttons when a pad
            // drives the menu (the device listening while it does), with what is held now
            bool pad = bind_prompt().on ? bind_pad_shown : bind_shows_pad(frontend.pad_prompts);
            bind_pad_shown = pad;
            std::vector<Frontend::WheelLine> lines;
            for (const WheelRow& r : bind_rows(pad)) {
                std::wstring g(r.group.begin(), r.group.end()), l(r.label.begin(), r.label.end());
                std::wstring v, h;
                for (char c : r.value) v += wchar_t((unsigned char)c);   // (Latin-1: a Spanish keyboard's Ñ)
                for (char c : r.hint) h += wchar_t((unsigned char)c);
                lines.push_back({g, l, v, h, r.fill, r.meter, r.live});
            }
            bool keys = bind_listening() && !bind_listening_pad();
            bool live_moved = lines.size() != frontend.bind_lines.size();
            for (size_t i = 0; !live_moved && i < lines.size(); i++) live_moved = lines[i].live != frontend.bind_lines[i].live;
            if (lines != frontend.bind_lines || keys != frontend.bind_keys) {
                frontend.set_bind_lines(lines);
                frontend.bind_keys = keys;
                frontend.invalidate();
            } else if (live_moved) {
                frontend.bind_lines = lines;
                if (frontend.showing_controls()) frontend.invalidate();
            }
        }
        for (PadKey k : g_pads.take_keys()) {   // the menus, as keys (START resumes from the pause menu)
            if (frontend.bind_keys) {   // CONTROLS waits for a key of the keyboard's: a pad's B / START only cancel
                if (k == PadKey::Back || k == PadKey::Start) bind_listen_cancel();
                continue;
            }
            static const int VK[] = {VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_RETURN, VK_ESCAPE, 'Q', 'E', 'G'};
            bool resume = frontend.screen() == Frontend::Screen::Pause;
            if (frontend.active()) {
                frontend.key(k == PadKey::Start ? (resume ? VK_ESCAPE : VK_RETURN) : VK[int(k)]);
                pad_in_menu = true;
            }
        }
        if (pad_pause && g_opt.menu && !frontend.active()) {
            frontend.open(Frontend::Screen::Pause);
            pad_in_menu = true;
            g_menu_open = g_hold = true;
        }
        press_update();
        parts.input = qpc_seconds() - input_from;
        parts.vibration = g_vibration_seconds;
        bool f12 = GetForegroundWindow() == presenter.hwnd() && (GetAsyncKeyState(VK_F12) & 0x8000);
        if (f12 && !f12_was_down) capture_2d = true;
        f12_was_down = f12;
        bool f9 = GetForegroundWindow() == presenter.hwnd() && (GetAsyncKeyState(VK_F9) & 0x8000);
        // (debugging aid: LW_SNAP_AT=N[,EVERY,COUNT] takes that snapshot by itself once the game
        // reaches frame N, then COUNT more one every EVERY frames)
        static uint64_t snap_at = 0, snap_every = 0, snap_left = 0;
        static bool snap_parsed = false;
        if (!snap_parsed) {
            snap_parsed = true;
            if (const char* e = getenv("LW_SNAP_AT")) sscanf(e, "%llu,%llu,%llu", &snap_at, &snap_every, &snap_left);
        }
        bool auto_snap = snap_at && built && built->frame >= snap_at;
        if (auto_snap) snap_at = snap_left && snap_every ? (snap_left--, built->frame + snap_every) : 0;
        if (((f9 && !f9_was_down) || auto_snap) && built) {   // debug snapshot of the scene on screen
            CreateDirectoryA("out/snap", nullptr);
            std::string base = "out/snap/snap_" + std::to_string(built->frame);
            save_snapshot((base + ".bin").c_str(), *built, layers_shown->vram);
            dump_scene(*scene, layers_shown->back.data(), layers_shown->front.data(), (base + ".txt").c_str());
            presenter.capture_next(base + ".bmp");
            if (FILE* f = fopen((base + ".ram").c_str(), "wb")) {   // the game's RAM too (taken while it runs)
                fwrite(g_ram, 1, RAM_SIZE, f);
                fclose(f);
            }
            printf("Snapshot saved to %s.bin (wheel %d)\n", base.c_str(), int(g_inputs.steer));
        }
        f9_was_down = f9;
        if (g_opt.shot_frame && shown != ~0ull && shown + 1 >= g_opt.shot_frame) capture_2d = true;
        // The 3D frame to draw. While interpolating, the picture shows the game
        // as it was at `shown_time`: a frame period plus the frames' lateness
        // before this image's moment on screen, so the next frame is always
        // here before it is needed and the motion stays even; a new frame is
        // taken once the picture reaches the one built. Otherwise at once.
        // While interpolating the frames come from the preparation thread
        // (their lateness includes its work), otherwise straight from the game
        // The attract is shown as the game draws it, whatever the setting: its
        // cameras beside the road, their long lenses and the cars going past
        // them close up were where smooth motion went wrong (the frames in
        // between have nothing of the arcade's own to go by), and an arcade
        // ORIGINAL start shows it first. The game itself follows the setting.
        // SR2_ATTRACT_SMOOTH=1: smooth there too (to compare)
        static const bool attract_smooth = getenv("SR2_ATTRACT_SMOOTH") && atoi(getenv("SR2_ATTRACT_SMOOTH")) == 1;
        bool interpolating = g_opt.interp && g_opt.replay.empty() && !g_opt.shot_frame && (attract_smooth || !g_in_attract);
        // MOTION ORIGINAL too: each new game frame is made ready on the
        // preparation thread as soon as the game has it, and shown once it is.
        // Made here, its 3D scene (5-7 ms at the Mountain's start, peaks of
        // 12-20) came on top of this image's own work, and at 120 Hz the image
        // that took a new frame missed its refresh: 85-110 images a second
        // instead of 120 by the castle. Replays and --shot still build here
        // (the same frame every time). SR2_BUILD_HERE=1: as before (to compare)
        static const bool build_here = getenv("SR2_BUILD_HERE") && atoi(getenv("SR2_BUILD_HERE")) == 1;
        bool prepared = interpolating || (!build_here && g_opt.replay.empty() && !g_opt.shot_frame);
        if (prepared != prep_on) {   // a frame it made earlier is not one to go back to
            prep_on = prepared;
            std::lock_guard<std::mutex> lock(ready_mutex);
            ready_queue.clear();
        }
        double display = display_clock.tick();
        std::shared_ptr<const R3DFrameState> latest;
        std::shared_ptr<Prepared> ready;                  // the newest one made ready
        std::vector<std::shared_ptr<Prepared>> waiting;   // those not taken yet, oldest first
        if (prepared) {
            std::lock_guard<std::mutex> lock(ready_mutex);
            // (the newest stays, taken or not: the timing follows it)
            while (ready_queue.size() > 1 && ready_queue.front()->serial <= taken_serial) ready_queue.pop_front();
            if (!ready_queue.empty()) ready = ready_queue.back();
            for (auto& q : ready_queue)
                if (q->serial > taken_serial) waiting.push_back(q);
        } else {
            std::lock_guard<std::mutex> lock(g_r3d_mutex);
            latest = g_r3d_latest;
        }
        if (ready && built && ready->state->frame < built->frame) ready.reset();   // made before the switch
        if (ready) latest = ready->state;
        if (latest && latest != seen) {
            // The time between the game's frames: the shorter of its last two
            // intervals. One frame further from the last than the rest (the game
            // skips a vblank as a screen changes, or a frame is left out because
            // the one before took long to make ready, as when a stage starts and
            // its textures come in) is not the game's pace: taken as such it put
            // the picture a frame period back for one image and forward again
            // with the next frame, the motion going back and then jumping
            if (seen) {
                double interval = std::clamp(latest->time - seen->time, 1.0 / 240, 0.1);
                next_period = std::min(interval, last_interval);
                last_interval = interval;
            }
            // How long after its vblank the frame was ready to take, plus how
            // far ahead of now this image's moment is: from the preparation
            // thread, when it finished; from the game, when this loop saw it
            double late = ready ? ready->ready_at - latest->time + (display - display_clock.last) : display - latest->time;
            // It rises at once with 1.5 ms to spare and eases down 1.7 ms per
            // second, so that later frames by a little do not each step the
            // motion back
            // (a single frame much later than the others, as when a stage
            // starts, left the picture that far behind for the next half
            // minute: while the delay is well above what the frames of the last
            // seconds needed, it eases down ten times as fast, the picture 2%
            // ahead of the game's pace for a second or two)
            late = std::clamp(late, 0.0, 0.05);
            static double late_peak[2] = {0, 0};   // the latest of this stretch of 120 frames, and of the one before
            static int late_count = 0;
            if (++late_count >= 120) late_count = 0, late_peak[1] = late_peak[0], late_peak[0] = 0;
            double needed = std::max(late_peak[0], late_peak[1]);   // (without this frame: it may be the hitch itself)
            late_peak[0] = std::max(late_peak[0], late);
            double ease = lateness > needed + 0.004 ? 0.0003 : 0.00003;
            lateness = late > lateness ? late + 0.0015 : std::max(lateness - ease, late);
            seen = latest;
        }
        double shown_time = display - lateness - next_period - 0.0005;
        // The frame to take: the next one in turn once the picture reaches the
        // one built (after a long stop, the one the picture's time is in)
        std::shared_ptr<Prepared> next_ready;
        if (interpolating && ready && (!built || shown_time >= built->time)) {
            if (!built) {
                next_ready = ready;
            } else {
                for (auto& w : waiting) {
                    if (w->state->frame < built->frame) continue;   // made before the switch
                    next_ready = w;
                    if (w->state->time >= shown_time) break;
                }
            }
        } else if (prepared && !interpolating && sync_locked && ready && ready->serial > taken_serial) {
            // SYNC TO MONITOR: each frame in turn, one per refresh. The newest at once
            // showed a frame twice and left the next out whenever one was made ready
            // just after this loop looked (a heavier scene); in turn it is only a
            // refresh later. At most one waits behind it: more are left out
            std::vector<std::shared_ptr<Prepared>> in_turn;
            for (auto& w : waiting)
                if (!built || w->state->frame >= built->frame) in_turn.push_back(w);   // (not those made before a switch)
            next_ready = in_turn.empty() ? ready : in_turn.size() > 2 ? in_turn[in_turn.size() - 2] : in_turn.front();
        } else if (prepared && !interpolating && ready && ready->serial > taken_serial) {
            next_ready = ready;   // without interpolation, the newest at once
        }
        std::shared_ptr<const R3DFrameState> next_state = prepared ? (next_ready ? next_ready->state : nullptr) : latest;
        bool take = next_state && next_state != built;
        // The 2D layers of each vblank are kept in a few copies: while the 3D
        // frames are interpolated, those of the 3D frame drawn are shown (the
        // picture runs behind the game; the preparation thread composes them
        // with it), unless the game stopped drawing 3D; otherwise the newest
        uint64_t newest_2d;
        {
            std::lock_guard<std::mutex> lock(snaps_mutex);
            poll_snapshots();
            newest_2d = snaps[newest_snap].frame;
        }
        bool follow = prepared && latest && newest_2d != ~0ull && newest_2d <= latest->vblank + 4;
        double scene_from = qpc_seconds(), scene_seconds = 0;   // 2D composition and 3D scene build here (CPU)
        const uint64_t shown_before = shown;
        // (shown = ~0: composed again here, as after a change of settings in the pause menu)
        uint64_t compose_up_to = !follow ? (newest_2d != shown ? newest_2d : ~0ull)
                                         : shown == ~0ull && built ? built->vblank : ~0ull;
        if (compose_up_to != ~0ull) take_snapshot(compose_up_to, own_layers);
        if (compose_up_to != ~0ull && own_layers.frame != ~0ull) {
            std::lock_guard<std::mutex> lock(prep_mutex);
            compose_2d(own_layers);
            if (!own_layers.sky_pictures.empty()) renderer.add_sky_pictures(own_layers.sky_pictures);
            if (!own_layers.overlays.empty()) renderer.add_overlays(own_layers.overlays);
            own_layers.sky_pictures.clear();
            own_layers.overlays.clear();
            apply_2d(own_layers);
            layers_prep.reset();
            scene_seconds += qpc_seconds() - scene_from;
        }
        if (take) {
            if (built) frame_period = std::clamp(next_state->time - built->time, 1.0 / 240, 0.1);
            built_from = built ? built->vblank : ~0ull;
            scene_from = qpc_seconds();
            if (next_ready) {   // made ready by the preparation thread, with the 2D layers of its vblank
                give_pictures(next_ready->serial);
                taken_serial = next_ready->serial;
                built_prep = next_ready;
                scene = &next_ready->scene;
                // (a frame number going back a long way is the game restarted from a saved state)
                const Layers2D& l = next_ready->layers;
                if (follow && l.frame != ~0ull && (shown == ~0ull || l.frame > shown || shown - l.frame > 8)) {
                    apply_2d(l);
                    layers_prep = next_ready;
                }
            } else {
                std::lock_guard<std::mutex> lock(prep_mutex);
                builder.set_fov_widened(g_wide_applied);
                builder.set_hide_blob_shadows(g_opt.shadows && g_opt.ray_tracing >= 1 && renderer.ray_tracing_available());
                builder.set_forest(forest_race(), g_opt.sun, g_opt.shadows);
                builder.set_texture_pack(texture_pack(), &g_texture_ram);
                builder.set_view_wide(g_opt.max_aspect > 4.0f / 3.0f + 0.01f ? std::max(1.0f, g_wide_view.load()) : 1.0f);
                builder.build(*next_state, own_scene);
                auto images = pack.take_new_images();
                if (!images.empty()) renderer.add_replacements(images);
                built_prep.reset();
                scene = &own_scene;
            }
            scene_seconds += qpc_seconds() - scene_from;
            built = next_state;
            renderer.set_scene(scene);
            // Debugging aid: LW_SPOTLOG=path writes the world viewport's spotlight every game frame
            static FILE* spot_log = getenv("LW_SPOTLOG") ? fopen(getenv("LW_SPOTLOG"), "w") : nullptr;
            if (spot_log) {
                int worlds = 0;
                for (const R3DViewport& v : scene->viewports)
                    if (v.world) {
                        worlds++;
                        fprintf(spot_log,
                                "%llu vp%d col %.0f%.0f%.0f c %.4f %.4f r %.4f %.4f start %.3f ext %.2f sun %.3f amb %.3f "
                                "fog %.5f/%.3f scroll %.3f far %.1f "
                                "light %.3f %.3f %.3f world %.3f %.3f %.3f\n",
                                (unsigned long long)built->frame, worlds, v.spot_color[0], v.spot_color[1], v.spot_color[2],
                                v.spot_center[0], v.spot_center[1], v.spot_radius[0], v.spot_radius[1], v.spot_start,
                                v.spot_extent, v.sun_intensity, v.ambient, v.fog_density, v.fog_ambient, v.scroll_fog,
                                v.scenery_far, v.sun[0], v.sun[1], v.sun[2],
                                v.world_axes[0] * v.sun[0] + v.world_axes[1] * v.sun[1] + v.world_axes[2] * v.sun[2],
                                v.world_axes[3] * v.sun[0] + v.world_axes[4] * v.sun[1] + v.world_axes[5] * v.sun[2],
                                v.world_axes[6] * v.sun[0] + v.world_axes[7] * v.sun[1] + v.world_axes[8] * v.sun[2]);
                    }
                if (!worlds) fprintf(spot_log, "%llu no world\n", (unsigned long long)built->frame);
                fflush(spot_log);
            }
            // Debugging aid: LW_FILM=first,count records that many game frames
            // as snapshots in out/film, to replay as a sequence
            static const char* film_rec = getenv("LW_FILM");
            static int film_saved = 0;
            if (film_rec && g_opt.replay.empty()) {
                unsigned long long first = 0;
                int count = 0, every = 1;   // optional third value: keep one frame in that many
                sscanf(film_rec, "%llu,%d,%d", &first, &count, &every);
                static unsigned long long film_last = 0;
                if (built->frame >= first && film_saved < count && (!film_saved || built->frame >= film_last + every)) {
                    film_last = built->frame;
                    CreateDirectoryA("out/film", nullptr);
                    char path[64];
                    snprintf(path, sizeof(path), "out/film/f_%06llu.bin", (unsigned long long)built->frame);
                    save_snapshot(path, *built, layers_shown->vram);
                    film_saved++;
                }
            }
        }
        int y0, y1, tex_dirty_rows = 0;
        if (g_texture_ram.take_dirty(tex_rows, y0, y1)) {
            double from = qpc_seconds();
            renderer.upload_texture_rows(tex_rows, y0, y1);
            parts.textures = qpc_seconds() - from;
            tex_dirty_rows = y1 - y0;
            g_tex_rows_second += tex_dirty_rows;
        }

        bool shot = g_opt.shot_frame && shown != ~0ull && shown >= g_opt.shot_frame;   // --shot N: screenshot and exit
        // A replayed scene is captured after a second on screen, once temporal
        // anti-aliasing (DLAA) has settled
        static uint64_t replay_presents = 0;
        // (debugging aid: LW_SETTLE=N images instead, to compare one image with the next: flicker)
        static const uint64_t settle = getenv("LW_SETTLE") ? strtoull(getenv("LW_SETTLE"), nullptr, 10) : 60;
        if (shot && !g_opt.replay.empty() && replay_presents++ < settle) shot = false;
        // Debugging aid: LW_SHOTS=N[,FROM[,TO]] saves one game frame in N as out/shots/<frame>.bmp
        static int shots_every = 0;
        static unsigned long long shots_from = 0, shots_to = ~0ull;
        static bool shots_parsed = false;
        if (!shots_parsed) {
            shots_parsed = true;
            if (const char* e = getenv("LW_SHOTS")) sscanf(e, "%d,%llu,%llu", &shots_every, &shots_from, &shots_to);
        }
        static uint64_t last_shot = 0;
        if (shots_every > 0 && shown != ~0ull && shown >= shots_from && shown <= shots_to &&
            shown >= last_shot + shots_every) {
            last_shot = shown;
            CreateDirectoryA("out/shots", nullptr);
            char path[64];
            snprintf(path, sizeof(path), "out/shots/%06llu.bmp", (unsigned long long)shown);
            presenter.capture_next(path);
        }
        if (shot) {
            presenter.capture_next("out/capture.bmp");
            g_texture_ram.dump("out/texture_ram.bin");
            dump_scene(*scene, layers_shown->back.data(), layers_shown->front.data(), "out/scene.txt");
            if (built && g_opt.replay.empty()) {
                CreateDirectoryA("out/snap", nullptr);
                save_snapshot("out/snap/shot.bin", *built, layers_shown->vram);
            }
        }
        // out/slow.log: each second where the game made fewer frames than it
        // should, or the window waited long for one, with what the frames took
        // to build (finding slowdowns players see without a debugging build)
        if (built && g_opt.replay.empty()) {
            static double second_from = 0;
            static uint64_t frame_from = 0;
            static int second_presents = 0;
            double now = qpc_seconds();
            second_presents++;
            if (second_from == 0) second_from = now, frame_from = built->frame, worst_parts = LoopParts{};
            double worst_gap = worst_parts.total;   // the longest time from one present call to the next
            if (now - second_from >= 1.0) {
                double game_fps = double(built->frame - frame_from) / (now - second_from);
                // (none: booting, or paused; a stutter: an image waited for
                // more than two refreshes of a 60 Hz screen, or under 55 a second)
                // (or, on a faster screen, a tenth of its refreshes missed: at
                // 120 Hz an image has 8.3 ms, and a GPU that takes 9 shows 90
                // a second without any gap that long)
                // (or a single refresh missed, whatever the screen: the calls
                // come up to a quarter of a refresh early or late by themselves,
                // so a gap of one and three quarters is an image shown twice.
                // At 120 Hz the 34 ms let stutters of up to three refreshes by)
                double refreshes = display_clock.period > 0 ? (now - second_from) / display_clock.period : 0;
                double gap_limit = display_clock.period > 0 ? std::min(0.034, 1.75 * display_clock.period) : 0.034;
                if (game_fps > 0 && (game_fps < 50 || worst_gap > gap_limit || second_presents < 55 || second_presents < 0.9 * refreshes)) {
                    // (written by the disk writer's thread: a slow drive must not
                    // make the next second slow too)
                    std::string slow_text;
                    char line[512];
                    snprintf(line, sizeof line, "frame %llu: game %.1f fps, %d presents, worst gap %.0f ms, build %.1f ms (worst %.1f), %zu polygons\n",
                            (unsigned long long)built->frame, game_fps, second_presents, worst_gap * 1000,
                            g_build_ms.load(), g_build_worst_ms.exchange(0), scene ? scene->polygons : size_t(0));
                    slow_text += line;
                    std::string gpu = renderer.worst_gpu_frame();
                    if (!gpu.empty()) slow_text += "    " + gpu + "; texture rows uploaded " + std::to_string(g_tex_rows_second) + "\n";
                    // Where that longest gap went: `wait` is the screen or the GPU
                    // late with an earlier image, the rest this thread's own work
                    const LoopParts& w = worst_parts;
                    double other = w.total - (w.wait + w.window + w.menu + w.input + w.scene + w.textures + w.gpu_wait +
                                              w.acquire + w.record + w.present);
                    snprintf(line, sizeof line, "    worst gap: wait %.1f window %.1f menu %.1f input %.1f (vibration %.1f) scene %.1f textures %.1f "
                                  "gpu wait %.1f acquire %.1f record %.1f present %.1f other %.1f\n",
                            w.wait * 1000, w.window * 1000, w.menu * 1000, w.input * 1000, w.vibration * 1000, w.scene * 1000,
                            w.textures * 1000, w.gpu_wait * 1000, w.acquire * 1000, w.record * 1000, w.present * 1000,
                            other * 1000);
                    slow_text += line;
                    disk_append("out/slow.log", std::move(slow_text));
                }
                g_build_worst_ms = 0;
                g_tex_rows_second = 0;
                renderer.worst_gpu_frame();
                worst_parts = LoopParts{};
                second_from = now, frame_from = built->frame, second_presents = 0;
            }
        }
        // The game makes ~57 frames per second; in between, the 3D scene is
        // drawn part way from the previous frame to the one built, at shown_time
        // on the game's own evenly spaced timeline
        static const char* fixed_interp = getenv("LW_INTERP");   // debugging aid: fixed position, e.g. 0.5
        if ((interpolating || fixed_interp) && built) {
            double now = qpc_seconds();
            double t = std::clamp((shown_time - built->time) / frame_period + 1.0, 0.0, 1.0);
            if (fixed_interp) t = std::clamp(atof(fixed_interp), 0.0, 1.0);
            renderer.set_interpolation(float(t));
            // The back layers move with the 3D when their 2D frames are those
            // of the two 3D frames it goes between
            bool paired = shift_to == built->vblank && shift_from == built_from;
            renderer.set_back_shift(paired ? float(1 - t) : 0.0f);
            if (g_pacing_log) pacing_sample(now, display, built->time - frame_period * (1 - t), *built);
        }
        static int film_presents = 0;
        if (!film.empty() && ++film_presents == 3) {
            char path[64];
            snprintf(path, sizeof(path), "out/film_out/%04zu.bmp", film_pos);
            presenter.capture_next(path);
        }
        {   // Debugging aid: LW_PRESENTLOG=1 prints the pictures presented each second
            static const bool log = getenv("LW_PRESENTLOG") != nullptr;
            static double from = 0;
            static int count = 0;
            if (log) {
                double now = qpc_seconds();
                if (from == 0) from = now;
                count++;
                if (now - from >= 1) {
                    printf("[present] %.1f/s (refresh %.1f Hz)\n", count / (now - from), 1.0 / display_clock.period);
                    from = now, count = 0;
                }
            }
        }
        presenter.frame([&](VkCommandBuffer cmd, VkImageView view, VkExtent2D extent) {
            renderer.record(cmd, view, extent);
            ui.record(cmd, view, extent);
            if (toast_shown) toast_layer.record(cmd, view, extent);   // over the menus too: their backdrop is opaque
        });
        {   // this image's turn, for out/slow.log
            const VkPresenter::LastFrame& f = presenter.last_frame();
            double now = qpc_seconds();
            parts.scene = scene_seconds;
            parts.gpu_wait = f.fence, parts.acquire = f.acquire, parts.record = f.record, parts.present = f.present;
            if (parts_skip > 0) parts_skip--;
            else if (parts_from > 0) {
                parts.total = now - parts_from;
                if (parts.total > worst_parts.total) worst_parts = parts;
            }
            parts_from = now;
        }
        if (g_frame_log) {
            const VkPresenter::LastFrame& f = presenter.last_frame();
            double t = interpolating && built ? std::clamp((shown_time - built->time) / frame_period + 1.0, 0.0, 1.0) : 1;
            frame_log("P %llu %.6f %.6f %.6f %.4f %llu %llu %.6f %d %d %.3f %d %.3f %.3f %.3f %.3f %.3f %.6f\n",
                      (unsigned long long)f.present_id, loop_from, display, shown_time, t,
                      (unsigned long long)(built ? built->frame : 0), (unsigned long long)(latest ? latest->frame : 0),
                      latest ? latest->time : 0.0, int(take), int(shown != shown_before), scene_seconds * 1000,
                      tex_dirty_rows, f.fence * 1000, f.acquire * 1000, f.record * 1000, f.present * 1000,
                      (qpc_seconds() - loop_from) * 1000, lateness);
            // (L: the loop's other parts for that image, as in out/slow.log, in ms)
            frame_log("L %llu %.3f %.3f %.3f %.3f %.3f %.3f\n", (unsigned long long)f.present_id, parts.wait * 1000,
                      parts.window * 1000, parts.menu * 1000, parts.input * 1000, parts.vibration * 1000, parts.textures * 1000);
            if (f.present_id) presented_id = f.present_id;
        }
        if (!film.empty() && film_presents >= 4) {   // next snapshot of the sequence
            film_presents = 0;
            if (++film_pos >= film.size() || !load_snapshot(film[film_pos].c_str())) break;
        }
        if (shot) {
            printf("Capture saved to out/capture.bmp (frame %llu, %zu polygons, %zu of %zu vertices moving)\n",
                   (unsigned long long)shown, scene->polygons, scene->moving, scene->vertices.size());
            break;
        }
        presents++;
        scene_total += scene_seconds;
        ULONGLONG now = GetTickCount64();
        if (now - last_title >= 1000) {
            // Where the time goes, in ms per frame: the game thread (CPU, without
            // its waits), the preparation thread (per game frame), this thread's
            // scene work and command recording, and the time blocked on the GPU
            // and the display (vsync)
            VkPresenter::Timing t = presenter.take_timing();
            uint64_t game_us = g_game_busy_us.exchange(0), game_n = g_game_frames.exchange(0);
            double per = t.frames ? 1000.0 / t.frames : 0;   // seconds summed over the presents -> ms per present
            double game_ms = game_n ? double(game_us) / 1000.0 / double(game_n) : 0;
            double scene_ms = presents ? scene_total * 1000.0 / double(presents) : 0;
            uint64_t prep_total = prep_us.exchange(0), prep_n = prep_frames.exchange(0);
            double prep_ms = prep_n ? double(prep_total) / 1000.0 / double(prep_n) : 0;
            char title[256];
            snprintf(title, sizeof(title),
                     "Sega Rally 2 Native by snicolast - %llu Hz display - frame %llu - %zu polygons | ms/frame: game %.1f, "
                     "prep %.1f, scene %.1f, render %.1f, GPU %.1f",
                     (unsigned long long)(presents * 1000 / (now - last_title)), (unsigned long long)(shown == ~0ull ? 0 : shown),
                     scene->polygons, game_ms, prep_ms, scene_ms, t.record * per, (t.gpu_wait + t.present) * per);
            SetWindowTextA(presenter.hwnd(), title);
            static ULONGLONG last_log = now;
            if (now - last_log >= 5000) {   // the same, in the log, every 5 s
                last_log = now;
                printf("[timing] frame %llu  %zu polygons  ms/frame: game %.2f  prep %.2f  scene %.2f  render %.2f  "
                       "GPU wait %.2f  present %.2f  (%llu Hz display)\n",
                       (unsigned long long)(shown == ~0ull ? 0 : shown), scene->polygons, game_ms, prep_ms, scene_ms, t.record * per,
                       t.gpu_wait * per, t.present * per, (unsigned long long)(presents * 1000 / (now - last_title)));
                fflush(stdout);
            }
            presents = 0;
            scene_total = 0;
            last_title = now;
        }
    }
    // Orderly exit: park the game thread, stop the audio, then the video
    stop_threads();
    g_quit = true;
    if (g_opt.replay.empty())
        for (int i = 0; i < 100 && !g_parked; i++) Sleep(10);   // a frame takes ~17 ms; 1 s is plenty
    g_audio.stop();
    backup_ram_save();
    stats_save();
    fflush(stdout);
    ui.shutdown();
    if (toast_shown) toast_layer.shutdown();
    toast.shutdown();
    frontend.shutdown();
    renderer.shutdown();
    presenter.shutdown();
    g_pads.shutdown();
    if (g_restart) {   // RESTART NOW: the same exe, command line, folder and environment, straight to the main menu
        SetEnvironmentVariableA("SR2_RESTARTED", "1");
        for (const char* aid : {"LW_MENU_KEYS", "LW_MENU_SHOT", "LW_MENU_FILM", "LW_MENU_FILM_KEYS", "LW_MENU_FILM_NOW"})
            SetEnvironmentVariableA(aid, nullptr);   // (debugging aids that drive one run only)
        // Debugging aid: LW_RESTART_FILM / _FILM_KEYS / _AUTO: the restarted run films itself
        // from its first picture (LW_MENU_FILM_NOW) into out/menu_film_r, with those keys and SR2_AUTO
        if (const char* f = getenv("LW_RESTART_FILM")) {
            SetEnvironmentVariableA("LW_MENU_FILM", f);
            SetEnvironmentVariableA("LW_MENU_FILM_NOW", "1");
            SetEnvironmentVariableA("LW_MENU_FILM_DIR", "out/menu_film_r");
            if (const char* k = getenv("LW_RESTART_FILM_KEYS")) SetEnvironmentVariableA("LW_MENU_FILM_KEYS", k);
            if (const char* a = getenv("LW_RESTART_AUTO")) SetEnvironmentVariableA("SR2_AUTO", a);
            SetEnvironmentVariableA("LW_RESTART_FILM", nullptr);
        }
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring cmd = GetCommandLineW();
        STARTUPINFOW si{sizeof(si)};
        HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE), err = GetStdHandle(STD_ERROR_HANDLE);
        bool files = out && out != INVALID_HANDLE_VALUE && GetFileType(out) == FILE_TYPE_DISK;   // (a test's redirected log goes on)
        if (files) {
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdOutput = out, si.hStdError = err, si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
            SetHandleInformation(out, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
            SetHandleInformation(err, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        }
        PROCESS_INFORMATION pi{};
        printf("[menu] restarting\n");
        fflush(stdout);
        if (CreateProcessW(exe, cmd.data(), nullptr, nullptr, files, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            printf("[menu] could not start the game again (%lu)\n", GetLastError());
        }
        ExitProcess(0);
    }
    console_prompt();
#ifndef _WIN32
    console_after_quit();   // the console mode: shut the Mac down
#endif
    ExitProcess(0);
}
