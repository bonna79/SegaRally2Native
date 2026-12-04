#!/usr/bin/env bash
# macOS (Apple Silicon) / Linux: what build.bat does on Windows.
#
#   ./build.sh [path/to/srally2.zip]   extracts the ROM (first time), recompiles
#                                      the PowerPC code, builds ./SegaRally2 and
#                                      runs the tests
#   ./build.sh --check                 no ROM: compiles the game's own sources
#                                      and runs the tests (portability check, CI)
#
# On macOS it also makes SegaRally2.app here, self-contained (the game, its
# files and the Vulkan drivers): double-click it, put it in the Dock or copy it
# to /Applications. Saves: ~/Library/Application Support/SegaRally2Native.
# tools/macos/console_mode.sh makes the Mac start straight into it.
#
# Needs: a C++20 compiler (Xcode Command Line Tools on macOS: xcode-select
# --install), CMake 3.20+, Python 3.10+, curl; Ninja if there is one. To run
# the game on macOS, the Vulkan loader with MoltenVK or KosmicKrisp (LunarG
# Vulkan SDK). Extra CMake options go in SR2_CMAKE_ARGS.
set -euo pipefail
cd "$(dirname "$0")"

# The macOS / Linux port's version (SegaRally2.app's version, the end of the build)
PORT_VERSION="1.5.1"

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

# macOS: SegaRally2.app, self-contained: the game, its files (data/ with the
# ROM, res/, textures/, fonts) and the Vulkan loader and drivers of the SDK.
# It runs on a Mac without the SDK or this folder (console_mode.h); saves go
# to ~/Library/Application Support/SegaRally2Native. It holds your ROM: keep
# it for yourself
vulkan_sdk_root() {   # lib/libvulkan.1.dylib and share/vulkan/icd.d under it
    local d
    for d in "${VULKAN_SDK:-}" $(ls -d "$HOME"/VulkanSDK/*/macOS 2>/dev/null | sort -V -r) /usr/local /opt/homebrew; do
        [ -n "$d" ] && [ -f "$d/lib/libvulkan.1.dylib" ] && [ -d "$d/share/vulkan/icd.d" ] && { echo "$d"; return 0; }
    done
    return 1
}
make_app() {
    local app=SegaRally2.app c
    c="$app/Contents"
    rm -rf "$app"
    mkdir -p "$c/MacOS" "$c/Resources/third_party" "$c/Resources/vulkan/icd.d" "$c/Frameworks"
    cat > "$c/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleExecutable</key><string>SegaRally2</string>
    <key>CFBundleIdentifier</key><string>local.segarally2native</string>
    <key>CFBundleName</key><string>Sega Rally 2</string>
    <key>CFBundleDisplayName</key><string>Sega Rally 2</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>$PORT_VERSION</string>
    <key>CFBundleVersion</key><string>$PORT_VERSION</string>
    <key>CFBundleIconFile</key><string>app</string>
    <key>LSMinimumSystemVersion</key><string>11.0</string>
    <key>NSHighResolutionCapable</key><true/>
    <key>LSApplicationCategoryType</key><string>public.app-category.racing-games</string>
    <key>GCSupportsGameMode</key><true/>
</dict>
</plist>
PLIST
    cp -f ./SegaRally2 "$c/MacOS/SegaRally2"
    # The game's files (cp -c: a copy-on-write clone on APFS, no extra space)
    local f
    for f in data res textures third_party/fonts third_party/menu; do
        [ -e "$f" ] || continue
        cp -cR "$f" "$c/Resources/$f" 2>/dev/null || cp -R "$f" "$c/Resources/$f"
    done
    # The Vulkan loader and the drivers (KosmicKrisp, MoltenVK), each driver's
    # manifest pointing at its library next to the loader
    local sdk
    if sdk="$(vulkan_sdk_root)"; then
        cp -L "$sdk/lib/libvulkan.1.dylib" "$c/Frameworks/"
        "$PY" - "$sdk/share/vulkan/icd.d" "$c/Frameworks" "$c/Resources/vulkan/icd.d" <<'PYICD' || echo "      (the Vulkan drivers could not be copied: the app uses the SDK's)"
import json, os, shutil, sys
icd_dir, fw, out = sys.argv[1], sys.argv[2], sys.argv[3]
for name in sorted(os.listdir(icd_dir)):
    if not name.endswith(".json") or not any(k in name.lower() for k in ("kosmickrisp", "moltenvk")):
        continue
    path = os.path.join(icd_dir, name)
    with open(path) as fp:
        manifest = json.load(fp)
    lib = manifest.get("ICD", {}).get("library_path", "")
    src = lib if os.path.isabs(lib) else os.path.normpath(os.path.join(icd_dir, lib))
    if not os.path.isfile(src):
        print(f"      {name}: {src} not found, left out")
        continue
    shutil.copy2(os.path.realpath(src), os.path.join(fw, os.path.basename(src)))
    # (the manifests in Resources/vulkan/icd.d: codesign refuses anything but code in Frameworks)
    manifest["ICD"]["library_path"] = "../../../Frameworks/" + os.path.basename(src)
    with open(os.path.join(out, name), "w") as fp:
        json.dump(manifest, fp, indent=4)
    print(f"      Vulkan driver {name}")
PYICD
        # Libraries outside the system that the copied ones need (and the app lacks)
        local dep
        for f in "$c"/Frameworks/*.dylib; do
            otool -L "$f" 2>/dev/null | tail -n +2 | awk '{print $1}' | while read -r dep; do
                case "$dep" in /usr/lib/*|/System/*) continue ;; esac
                [ "$(basename "$dep")" = "$(basename "$f")" ] && continue
                [ -e "$c/Frameworks/$(basename "$dep")" ] && continue
                echo "      warning: $(basename "$f") needs $dep, not in the app"
            done
        done
    else
        echo "      (no Vulkan SDK found: the app will use the one installed on the Mac)"
    fi
    if command -v sips >/dev/null 2>&1; then   # the icon from res/app.ico
        sips -s format icns res/app.ico --out "$c/Resources/app.icns" >/dev/null 2>&1 || rm -f "$c/Resources/app.icns"
    fi
    # Signed again as a whole (ad hoc): the copied libraries keep working inside it
    if command -v codesign >/dev/null 2>&1; then
        xattr -cr "$app" 2>/dev/null || true   # (Finder data and quarantine flags stop codesign)
        local err
        if ! err="$(codesign --force --deep --sign - "$app" 2>&1)"; then
            echo "      codesign failed, the app may not start:"
            printf '%s\n' "$err" | sed 's/^/        /' | tail -5
        fi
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
    echo "Done: ./SegaRally2 (macOS / Linux port $PORT_VERSION)"
    [ -d SegaRally2.app ] && echo "      SegaRally2.app: double-click it to play (it can be copied to /Applications)"
else
    echo "Done: compile check (no game linked without a ROM)"
fi
[ "$TESTS_OK" = 1 ] || echo "Warning: the tests did not build or did not pass (see above)."
exit 0
