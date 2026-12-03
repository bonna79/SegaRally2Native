#!/bin/bash
# Console mode: this Mac starts straight into Sega Rally 2 (meant for a macOS
# installed only for the game, for example on an external SSD).
#
#   tools/macos/console_mode.sh install [path/to/SegaRally2.app]
#   tools/macos/console_mode.sh uninstall
#   tools/macos/console_mode.sh status
#
# install: copies SegaRally2.app to /Applications, opens it at login,
# turns the console mode on (full screen; BACK + START held 3 s on a pad
# quits; quitting shuts the Mac down), hides the Dock and the menu bar and
# makes the desktop black. Then it lists what needs an administrator or
# System Settings (automatic login, no sleep). uninstall puts all of that back.
# To try it without shutting down: SR2_NO_SHUTDOWN=1 open /Applications/SegaRally2.app
set -euo pipefail

APP_NAME="SegaRally2.app"
DEST="/Applications/$APP_NAME"
FILES="$HOME/Library/Application Support/SegaRally2Native"
STATE="$FILES/console_state"   # what install changed, for uninstall
BLACK="/System/Library/Desktop Pictures/Solid Colors/Black.png"

say() { printf '%s\n' "$*"; }
fail() { say "Error: $*" >&2; exit 1; }

login_item_add() {
    osascript -e "tell application \"System Events\" to make login item at end with properties {path:\"$DEST\", hidden:false}" >/dev/null
}
login_item_remove() {
    osascript -e 'tell application "System Events" to delete (every login item whose name is "SegaRally2")' >/dev/null 2>&1 || true
    osascript -e 'tell application "System Events" to delete (every login item whose name is "Sega Rally 2")' >/dev/null 2>&1 || true
}

do_install() {
    local src="${1:-$(cd "$(dirname "$0")/../.." && pwd)/$APP_NAME}"
    [ -d "$src/Contents/MacOS" ] || fail "$src not found: run ./build.sh first (it makes SegaRally2.app)"
    [ -f "$src/Contents/Resources/data/crom.bin" ] || fail "$src is not self-contained (no data/ inside): rebuild it with ./build.sh"
    mkdir -p "$FILES"

    say "1. Copying the app to $DEST"
    if [ "$(cd "$src" && pwd)" != "$DEST" ]; then
        rm -rf "$DEST"
        cp -cR "$src" "$DEST" 2>/dev/null || cp -R "$src" "$DEST"
    fi

    say "2. Opening it at login (macOS may ask to let Terminal control System Events: allow it)"
    login_item_remove
    login_item_add || say "   (could not add it: System Settings > General > Login Items, add $DEST by hand)"

    say "3. Console mode on"
    touch "$FILES/console_mode"

    say "4. Dock and menu bar hidden, desktop black"
    if [ ! -f "$STATE" ]; then   # the settings as they were, once
        {
            echo "dock_autohide=$(defaults read com.apple.dock autohide 2>/dev/null || echo 0)"
            echo "menubar_hide=$(defaults read NSGlobalDomain _HIDEMENUBAR 2>/dev/null || echo 0)"
            echo "wallpaper=$(osascript -e 'tell application "System Events" to get picture of desktop 1' 2>/dev/null || echo)"
        } > "$STATE"
    fi
    defaults write com.apple.dock autohide -bool true
    defaults write NSGlobalDomain _HIDEMENUBAR -bool true
    killall Dock 2>/dev/null || true
    if [ -f "$BLACK" ]; then
        osascript -e "tell application \"System Events\" to tell every desktop to set picture to \"$BLACK\"" >/dev/null 2>&1 || true
    fi

    say
    say "Done. Still to do by hand (once):"
    say "  a. System Settings > Users & Groups > Automatically log in as: this user"
    say "     (FileVault must be off: System Settings > Privacy & Security > FileVault)"
    say "  b. No sleep, no screen saver (asks for the administrator password):"
    say "       sudo pmset -a sleep 0 displaysleep 0 disksleep 0"
    say "  c. Optional, fewer background tasks:"
    say "       sudo mdutil -a -i off"
    say "     and turn off Siri, Apple Intelligence and automatic updates in System Settings"
    say "  d. The first time the game shuts the Mac down, macOS asks to let it"
    say "     control System Events: allow it (or the Mac stays on)"
    say
    say "Try it now without shutting down:  SR2_NO_SHUTDOWN=1 open $DEST"
}

do_uninstall() {
    say "Console mode off, login item removed"
    rm -f "$FILES/console_mode"
    login_item_remove
    if [ -f "$STATE" ]; then
        local dock_autohide menubar_hide wallpaper
        dock_autohide="$(sed -n 's/^dock_autohide=//p' "$STATE")"
        menubar_hide="$(sed -n 's/^menubar_hide=//p' "$STATE")"
        wallpaper="$(sed -n 's/^wallpaper=//p' "$STATE")"
        [ "$dock_autohide" = 1 ] && defaults write com.apple.dock autohide -bool true || defaults write com.apple.dock autohide -bool false
        [ "$menubar_hide" = 1 ] && defaults write NSGlobalDomain _HIDEMENUBAR -bool true || defaults write NSGlobalDomain _HIDEMENUBAR -bool false
        killall Dock 2>/dev/null || true
        if [ -n "$wallpaper" ] && [ -f "$wallpaper" ]; then
            osascript -e "tell application \"System Events\" to tell every desktop to set picture to \"$wallpaper\"" >/dev/null 2>&1 || true
        fi
        rm -f "$STATE"
        say "Dock, menu bar and desktop as they were"
    fi
    say "$DEST is left in place (delete it if you like). Automatic login and pmset: change them back by hand"
}

do_status() {
    [ -f "$FILES/console_mode" ] && say "console mode: on" || say "console mode: off"
    [ -d "$DEST" ] && say "app: $DEST" || say "app: not in /Applications"
    osascript -e 'tell application "System Events" to get the name of every login item' 2>/dev/null | sed 's/^/login items: /' || true
}

[ "$(uname)" = "Darwin" ] || fail "macOS only"
case "${1:-}" in
    install) do_install "${2:-}" ;;
    uninstall) do_uninstall ;;
    status) do_status ;;
    *) sed -n '2,15p' "$0"; exit 1 ;;
esac
