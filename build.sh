#!/usr/bin/env bash
# macOS (Apple Silicon) / Linux: what build.bat does on Windows.
#
#   ./build.sh [path/to/srally2.zip]   extracts the ROM (first time), recompiles
#                                      the PowerPC code, builds ./SegaRally2 and
#                                      runs the tests
#   ./build.sh --check                 no ROM: compiles the game's own sources
#                                      and runs the tests (portability check, CI)
#
# On macOS it also makes SegaRally2.app here: double-click it (or put it in
# the Dock) to play. It runs ./SegaRally2 in this folder, where data/, res/
# and save/ are, and writes its log to run.log. Keep it in this folder.
#
# Needs: a C++20 compiler (Xcode Command Line Tools on macOS: xcode-select
# --install), CMake 3.20+, Python 3.10+, curl; Ninja if there is one. To run
# the game on macOS, the Vulkan loader with MoltenVK or KosmicKrisp (LunarG
# Vulkan SDK). Extra CMake options go in SR2_CMAKE_ARGS.
set -euo pipefail
cd "$(dirname "$0")"

CHECK_ONLY=0
ZIP=""
for a in "$@"; do
    case "$a" in
        --check) CHECK_ONLY=1 ;;
        -h|--help) sed -n '2,15p' "$0"; exit 0 ;;
        *) ZIP="$a" ;;
    esac
done
[ -z "$ZIP" ] && ZIP="${SR2_ROM_ZIP:-$PWD/srally2.zip}"
BUILD_DIR="${SR2_BUILD_DIR:-build/cmake}"

fail() { echo; echo "Build failed: $*" >&2; exit 1; }
need() { command -v "$1" >/dev/null 2>&1 || fail "$1 not found. $2"; }

need cmake "Install CMake 3.20 or later (macOS: brew install cmake)."
need curl "Install curl."
if [ "$(uname)" = "Darwin" ] && ! xcode-select -p >/dev/null 2>&1; then
    fail "the Xcode Command Line Tools are not installed: run xcode-select --install"
fi

if [ "$CHECK_ONLY" = 0 ]; then
    PY=""
    for p in python3 python; do
        if command -v "$p" >/dev/null 2>&1 && "$p" -c 'import sys; sys.exit(sys.version_info < (3, 10))' 2>/dev/null; then
            PY="$p"; break
        fi
    done
    [ -n "$PY" ] || fail "Python 3.10 or later not found (macOS: brew install python)."

    if [ ! -f data/crom.bin ] || [ ! -f data/drive_program.bin ]; then
        [ -f "$ZIP" ] || fail "ROM not found (\"$ZIP\"): pass the path to srally2.zip as an argument
(./build.sh ~/roms/srally2.zip), in the SR2_ROM_ZIP environment variable, or put it next to build.sh.
Only needed the first time: it is extracted into data/. Without a ROM, ./build.sh --check compiles only."
        echo "[1/4] Extracting the ROM"
        "$PY" tools/romtool.py "$ZIP" data || fail "see the message above."
    fi
    echo "[2/4] Recompiling the PowerPC code"
    "$PY" tools/recomp.py data/crom.bin build/gen || fail "see the message above."
else
    echo "[1/4] No ROM (--check): the game's own sources are compiled, not linked"
    echo "[2/4] (no PowerPC code to recompile)"
    if [ -f build/gen/files.cmake ]; then
        echo "      (build/gen is there from an earlier build: it is used, so the game is linked too)"
    fi
fi

# SDL3 and miniz (third_party/deps.txt: name, file, URL, SHA256), downloaded
# once into third_party/downloads, where CMake takes them from
echo "[3/4] Libraries (third_party/deps.txt)"
sha256() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1
    else shasum -a 256 "$1" | cut -d' ' -f1; fi
}
mkdir -p third_party/downloads
grep -v '^\s*#' third_party/deps.txt | while read -r name file url hash; do
    [ -n "${name:-}" ] || continue
    dest="third_party/downloads/$file"
    if [ -f "$dest" ] && [ "$(sha256 "$dest")" = "$hash" ]; then continue; fi
    echo "      $name: $url"
    ok=0
    for attempt in 1 2 3 4; do
        if curl -fsSL --retry 2 -o "$dest.part" "$url" && [ "$(sha256 "$dest.part")" = "$hash" ]; then
            mv "$dest.part" "$dest"; ok=1; break
        fi
        rm -f "$dest.part"
        sleep $((attempt * 2))
    done
    [ "$ok" = 1 ] || fail "could not download $file. Save it from $url into third_party/downloads/ and run build.sh again."
done

echo "[4/4] Building"
GEN=()
command -v ninja >/dev/null 2>&1 && GEN=(-G Ninja)
JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
# shellcheck disable=SC2086
cmake -S . -B "$BUILD_DIR" "${GEN[@]}" -DCMAKE_BUILD_TYPE=Release ${SR2_CMAKE_ARGS:-} || fail "see the message above."
cmake --build "$BUILD_DIR" --target SegaRally2 -j "$JOBS" || fail "see the message above."
if [ -f "$BUILD_DIR/SegaRally2" ]; then
    cp -f "$BUILD_DIR/SegaRally2" ./SegaRally2
fi

# macOS: SegaRally2.app, a launcher for ./SegaRally2 in this folder
make_app() {
    local app=SegaRally2.app
    rm -rf "$app"
    mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
    cat > "$app/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleExecutable</key><string>SegaRally2</string>
    <key>CFBundleIdentifier</key><string>local.segarally2native</string>
    <key>CFBundleName</key><string>Sega Rally 2</string>
    <key>CFBundleDisplayName</key><string>Sega Rally 2</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>1.0</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>CFBundleIconFile</key><string>app</string>
    <key>LSMinimumSystemVersion</key><string>11.0</string>
    <key>NSHighResolutionCapable</key><true/>
    <key>LSApplicationCategoryType</key><string>public.app-category.racing-games</string>
</dict>
</plist>
PLIST
    cat > "$app/Contents/MacOS/SegaRally2" <<'LAUNCHER'
#!/bin/bash
# Sega Rally 2 Native: ./SegaRally2 in the folder this app is in (data/, res/, save/)
cd "$(dirname "$0")/../../.." || exit 1
args=()
for a in "$@"; do
    case "$a" in -psn_*) ;; *) args+=("$a") ;; esac   # (Finder's process serial number)
done
exec ./SegaRally2 "${args[@]}" > run.log 2>&1
LAUNCHER
    chmod +x "$app/Contents/MacOS/SegaRally2"
    # The icon from res/app.ico, if macOS's sips can convert it
    if command -v sips >/dev/null 2>&1; then
        sips -s format icns res/app.ico --out "$app/Contents/Resources/app.icns" >/dev/null 2>&1 ||
            rm -f "$app/Contents/Resources/app.icns"
    fi
    touch "$app"   # Finder picks up the new bundle
}
if [ "$(uname)" = "Darwin" ] && [ "$CHECK_ONLY" = 0 ] && [ -f ./SegaRally2 ]; then
    make_app || echo "Warning: SegaRally2.app could not be made (./SegaRally2 still works)."
fi

TESTS_OK=1
cmake --build "$BUILD_DIR" -j "$JOBS" || TESTS_OK=0
if [ "$TESTS_OK" = 1 ]; then
    ctest --test-dir "$BUILD_DIR" --output-on-failure || TESTS_OK=0
fi
echo
if [ -f ./SegaRally2 ] && [ "$CHECK_ONLY" = 0 ]; then
    echo "Done: ./SegaRally2"
    [ -d SegaRally2.app ] && echo "      SegaRally2.app: double-click it to play (log in run.log)"
else
    echo "Done: compile check (no game linked without a ROM)"
fi
[ "$TESTS_OK" = 1 ] || echo "Warning: the tests did not build or did not pass (see above)."
exit 0
