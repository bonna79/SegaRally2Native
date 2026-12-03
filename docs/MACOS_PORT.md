# macOS (Apple Silicon) / Linux port — status and plan

Fork: `bonna79/SegaRally2Native`, branch `macos-port`. Upstream: `snicolast/SegaRally2Native` (Windows only).

## Principles
- Windows code stays untouched (`#ifdef _WIN32` or separate files), so upstream changes merge easily.
- Outside Windows: **SDL3** for window, Vulkan surface, audio and keyboard; **stb** for PNG and font
  rasterisation; small **Win32 stand-in headers** in `src/platform/compat/` (only on the include path
  when not on Windows), so `app.cpp` / `frontend.cpp` change as little as possible.
- Vulkan on macOS: MoltenVK 1.3 or KosmicKrisp (both in the LunarG Vulkan SDK). No ray tracing there:
  it is already optional in the renderer (`ray_query_`).

## What is already portable
- PowerPC recompiler (`tools/recomp.py`, `src/runtime/ppc_rt.h`): standard C++, no x86 intrinsics,
  `fctiw` saturates explicitly. Only `_byteswap_*`, `_BitScanReverse`, `__popcnt` need `__builtin_*`.
- Renderer, SCSP, DSB2, Musashi, Z80, game logic, SDL3 gamepads/wheels/force feedback.
- Keep `-ffp-contract=off -fno-strict-aliasing -fwrapv` (same FP/aliasing behaviour as MSVC).

## Work list
| # | Area | Files | Non-Windows replacement | Status |
|---|---|---|---|---|
| 1 | Build | `CMakeLists.txt`, `build.sh` | non-Windows branch, gen code optional (compile-only without ROM) | done (`./build.sh`, `./build.sh --check` without ROM) |
| 2 | Small Win32 APIs | ~15 files | `src/platform/compat/*.h` + `win32_compat.cpp` (POSIX, std::filesystem, std::chrono, pthread, BSD sockets) | done; GDI declared there, implemented with #7 |
| 3 | Window + input | `vk_presenter.cpp`, `app.cpp`, `app_input.cpp`, `bindings.cpp` | `vk_presenter_sdl.cpp`; SDL events translated to the `WM_*` messages `input_hook` expects | done (SDL event watch: gamepad.cpp still empties the queue) |
| 4 | Vulkan on macOS | `vk_presenter_sdl.cpp` | portability enumeration, fallback without `present_wait`/`present_id`/DWM timing | done; checked on lavapipe (Linux), to try on MoltenVK |
| 5 | Audio | `audio_out.cpp` (WASAPI) | `audio_out_sdl.cpp` (SDL3 audio stream) | done; achievement chime (`PlaySoundW`) through SDL too |
| 6 | Images | `image_io.cpp`, WIC in `frontend.cpp` | `image_io_stb.cpp` | done (WIC in `frontend.cpp` behind `#ifdef _WIN32`) |
| 7 | Menu text | `ui_draw.cpp`, `frontend.cpp`, `achievement_toast.cpp` (GDI) | `ui_draw_stb.cpp` (stb_truetype) | done (GDI's font calls answered there, GDI metrics) |
| 8 | Splash video | `splash_video.cpp` (Media Foundation) | `splash_video_stub.cpp` (skipped), AVFoundation later | stub done |
| 9 | DLSS | — | `dlss_stub.cpp` (already exists) | done |

Estimate: first build that runs ≈ 2 weeks of work; polished port 3–5 weeks.
Testing needs a Mac with Apple Silicon (Xcode CLT, CMake, LunarG Vulkan SDK) and your own `srally2.zip`.

## Linux compile check (no ROM, headless container)
```
cmake -S . -B build/lx -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DSDL_X11=OFF -DSDL_WAYLAND=OFF -DSDL_KMSDRM=OFF -DSDL_UNIX_CONSOLE_BUILD=ON \
  -DCMAKE_CXX_FLAGS=-ferror-limit=0
ninja -C build/lx -k 0 SegaRally2 sr2_video
```
SDL3 and miniz archives go in `third_party/downloads/` (names and SHA256 in `third_party/deps.txt`).

## Keys on macOS
- Full screen: F11 (fn+F11 on a Mac keyboard) or Option+Return (Alt+Enter on Windows).
- Cmd+key combinations are left to macOS (Cmd+Q quits, as closing the window does).
