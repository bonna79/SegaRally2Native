// Outside Windows: the self-contained SegaRally2.app and the console mode.
//
// SegaRally2.app (build.sh on macOS) carries the game's files (data/, res/,
// textures/, third_party/fonts) and its own Vulkan loader and drivers. Run
// from it, the game works in ~/Library/Application Support/SegaRally2Native:
// save/ and out/ are there, the rest are links into the app.
//
// The console mode (tools/macos/console_mode.sh) turns the Mac into a Sega
// Rally 2 machine: the game starts at login full screen, BACK + START held on
// a pad for 3 seconds quits it, and quitting it shuts the Mac down. It is on
// while the file console_mode is in that folder (or SR2_CONSOLE=1);
// SR2_NO_SHUTDOWN=1 quits without shutting down (for trying it out).
#pragma once

// Before anything else in main(): from the app, into its folder of files
void console_app_folder_setup();
// The console mode is on (read once)
bool console_mode();
// Called every frame in the console mode: true once BACK + START have been
// held together on any pad for 3 seconds
bool console_quit_combo();
// After the orderly exit, in the console mode: shut the Mac down
void console_after_quit();
