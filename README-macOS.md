# Sega Rally 2 Native for macOS (Apple Silicon)

*Italiano: [LEGGIMI-macOS.md](LEGGIMI-macOS.md)*

An unofficial macOS port of [Sega Rally 2 Native](https://github.com/snicolast/SegaRally2Native). It is not an emulator: the original arcade program is recompiled on **your own Mac** from **your own copy** of the game, and drawn with a modern Vulkan renderer (MetalFX upscaling on Apple GPUs).

> **The ROM is not included, and never will be.** This repository holds no ROM, no game code, no music and no voices. You need your own copy of the arcade game, `srally2.zip`. The game is built from it on your Mac.
>
> **No ready-made downloads.** The [LICENSE](LICENSE) does not allow anyone to share a compiled build, because a build contains the game recompiled from the ROM. Everyone builds it themselves. Do not share your `SegaRally2.app`: it contains your ROM.

## What you need

- A Mac with Apple Silicon (M1 or later) and a recent macOS.
- Your own **`srally2.zip`**, the Sega Rally 2 arcade ROM set (MAME name). Do not unzip it.
- About 3 GB of free disk space.

## 1. Install the tools (once)

Open **Terminal** and paste these one block at a time.

Xcode command line tools (a window asks you to confirm):

```
xcode-select --install
```

[Homebrew](https://brew.sh), if you do not have it yet:

```
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"
```

CMake, Ninja and Python:

```
brew install cmake ninja python git
```

The **Vulkan SDK for macOS** from LunarG: download it from <https://vulkan.lunarg.com/sdk/home#mac> and install it in its default place (`~/VulkanSDK`). The build finds it by itself.

## 2. Download the source

```
cd ~
git clone -b macos-port https://github.com/bonna79/SegaRally2Native.git
```

You can also download the source zip of a [release](https://github.com/bonna79/SegaRally2Native/releases) and unzip it in your home folder as `SegaRally2Native`.

## 3. Put the ROM in place

Copy your **`srally2.zip`** (still zipped) into the `SegaRally2Native` folder, next to `build.sh`:

```
SegaRally2Native/
├── build.sh
├── srally2.zip      ← your ROM goes here
├── src/
└── ...
```

You can keep it somewhere else and pass its path instead: `./build.sh ~/roms/srally2.zip`.

The first build extracts what it needs from the zip into `data/`. After that, the zip is no longer needed for later builds.

## 4. Build

```
cd ~/SegaRally2Native
./build.sh
```

The first time it downloads the libraries and recompiles the game: a few minutes. It ends with `Done: ./SegaRally2 (macOS / Linux port …)`.

## 5. Play

```
open SegaRally2.app
```

Or double-click **SegaRally2.app** in Finder. You can drag it to the Dock or copy it to **Applications**: it is self-contained. The first time macOS may block it because it is not signed. If it does, right-click the app, choose **Open**, then **Open** again.

Your settings, records and saves are kept in `~/Library/Application Support/SegaRally2Native`.

## Update to a new version

```
cd ~/SegaRally2Native
git checkout macos-port
git pull
./build.sh
```

Your settings stay as they are.

## Mac settings in the menu

In **SETTINGS > DISPLAY**:

- **UPSCALER**: OFF, METALFX SPATIAL (the default) or METALFX TEMPORAL.
- **UPSCALER QUALITY**: PERFORMANCE 67%, BALANCED 75% (the default), QUALITY 85%, or NATIVE 100% (TEMPORAL only: the sharpest and heaviest, for faster Macs; the resolution drops for a moment by itself when the GPU is too busy).
- These two apply after a restart, which the game offers when you leave the settings.

In **PICTURE**, **SHARPEN** is OFF, LOW, MEDIUM (the default) or HIGH. HIGH suits METALFX TEMPORAL.

Full screen: fn+F11 or Option+Return. Opening the app from Finder also gives macOS Game Mode.

## Problems

- **"ROM not found"**: `srally2.zip` is not next to `build.sh`. Move it there or pass its path to `./build.sh`.
- **"Vulkan" errors when building or starting**: install the LunarG Vulkan SDK in `~/VulkanSDK`, then run `./build.sh` again.
- **The game's log**: `~/Library/Application Support/SegaRally2Native/run.log`. Seconds with dropped frames go to `out/slow.log` in the same folder.

## Thanks

A big thank you to **[snicolast](https://github.com/snicolast)** for the huge work on **[Sega Rally 2 Native](https://github.com/snicolast/SegaRally2Native)**: the recompiled game, the Vulkan renderer, the menus and everything this port is built on. This macOS port only adds the Mac side; all the credit for the game goes there.

Sega Rally 2 is a trademark of SEGA. This is a fan project, not affiliated with or endorsed by SEGA.
