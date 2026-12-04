// Outside Windows: the self-contained SegaRally2.app and the console mode
// (console_mode.h)
#include "console_mode.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

// ~/Library/Application Support/SegaRally2Native (macOS), ~/.local/share/SegaRally2Native elsewhere
fs::path files_folder() {
    const char* home = getenv("HOME");
    if (!home || !*home) return {};
#if defined(__APPLE__)
    return fs::path(home) / "Library" / "Application Support" / "SegaRally2Native";
#else
    return fs::path(home) / ".local" / "share" / "SegaRally2Native";
#endif
}

bool env_on(const char* name) {
    const char* v = getenv(name);
    return v && *v && *v != '0';
}

}  // namespace

void console_app_folder_setup() {
#if defined(__APPLE__)
    // SDL_GetBasePath: the app's Contents/Resources/ when run from an app
    const char* base = SDL_GetBasePath();
    if (!base) return;
    // Only inside an app (…/X.app/Contents/Resources/): ./SegaRally2 in the
    // repository folder, which has data/ and res/ too, stays where it is
    std::string b = base;
    if (b.find(".app/Contents/Resources") == std::string::npos) return;
    fs::path resources = base;
    std::error_code ec;
    if (!fs::exists(resources / "data" / "crom.bin", ec) || !fs::exists(resources / "res", ec)) return;   // not a self-contained app
    fs::path folder = files_folder();
    if (folder.empty()) return;
    fs::create_directories(folder / "save", ec);
    // The game's files: links into the app, made again each time (the app may have moved)
    for (const char* name : {"data", "res", "textures", "third_party"}) {
        fs::path link = folder / name, target = resources / name;
        if (!fs::exists(target, ec)) continue;
        if (fs::is_symlink(link, ec)) fs::remove(link, ec);
        else if (fs::exists(link, ec)) continue;   // a real folder put there by the player: theirs
        fs::create_directory_symlink(target, link, ec);
        if (ec) fprintf(stderr, "[app] could not link %s: %s\n", link.c_str(), ec.message().c_str());
    }
    if (chdir(folder.c_str()) != 0) return;
    // Started from Finder or at login, the log has nowhere to go: run.log there
    if (!isatty(STDOUT_FILENO) && freopen((folder / "run.log").c_str(), "w", stdout)) dup2(fileno(stdout), STDERR_FILENO);
    printf("[app] self-contained app: its files in %s\n", folder.c_str());
#endif
}

bool console_mode() {
    static const bool on = [] {
        std::error_code ec;
        fs::path folder = files_folder();
        bool c = env_on("SR2_CONSOLE") || (!folder.empty() && fs::exists(folder / "console_mode", ec));
        if (c) printf("[console] console mode: BACK + START held 3 s quits%s\n",
                      env_on("SR2_NO_SHUTDOWN") ? " (SR2_NO_SHUTDOWN: no shutdown)" : " and shuts the Mac down");
        return c;
    }();
    return on;
}

bool console_quit_combo() {
    static Uint64 held_since = 0;
    bool held = false;
    int n = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
        for (int i = 0; i < n && !held; i++) {
            SDL_Gamepad* pad = SDL_GetGamepadFromID(ids[i]);   // (opened by gamepad.cpp)
            held = pad && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK) && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_START);
        }
        SDL_free(ids);
    }
    if (!held) {
        held_since = 0;
        return false;
    }
    Uint64 now = SDL_GetTicks();
    if (!held_since) held_since = now;
    if (now - held_since < 3000) return false;
    printf("[console] BACK + START held: quitting\n");
    return true;
}

void console_after_quit() {
    if (!console_mode() || env_on("SR2_NO_SHUTDOWN")) return;
    printf("[console] shutting the Mac down\n");
    fflush(stdout);
#if defined(__APPLE__)
    // (macOS asks once to let the game control System Events: allow it)
    int r = system("/usr/bin/osascript -e 'tell application \"System Events\" to shut down'");
    if (r != 0) fprintf(stderr, "[console] the shutdown was refused (System Settings > Privacy & Security > Automation)\n");
#else
    if (system("systemctl poweroff") != 0) fprintf(stderr, "[console] the shutdown was refused\n");
#endif
}
