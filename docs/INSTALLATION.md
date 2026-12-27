# Installation, Configuration & Troubleshooting Guide

This guide covers every way to install, configure, and troubleshoot **BPRecomp** on Apple Silicon Macs.

> [!IMPORTANT]
> **Bring Your Own Copy (BYOC)**
>
> BPRecomp does **not** include any copyrighted files from *Burnout Paradise: The Ultimate Box*. You must supply your own legally owned **Windows PC v1.1.0.0 (*The Ultimate Box*)** installation.

---

## Table of Contents

- [System Requirements & Supported Editions](#system-requirements--supported-editions)
- [Method 1: One-Command Quick Install (Recommended)](#method-1-one-command-quick-install-recommended)
- [Method 2: Local Clone Install](#method-2-local-clone-install)
- [Method 3: Manual Developer Build](#method-3-manual-developer-build)
- [Installer CLI Reference (`install.sh`)](#installer-cli-reference-installsh)
- [App Bundle Packaging (`tools/package_app.sh`)](#app-bundle-packaging-toolspackage_appsh)
- [How Game Data Discovery Works](#how-game-data-discovery-works)
- [Controls, Display Modes & Configuration](#controls-display-modes--configuration)
- [Troubleshooting](#troubleshooting)

---

## System Requirements & Supported Editions

| Requirement | Supported | Notes |
|---|---|---|
| **Processor** | Apple Silicon (M1 / M2 / M3 / M4 series) | ARM64 native; Intel Macs are not currently supported |
| **Operating System** | macOS 14.0 (Sonoma) or later | Metal 3 + modern AVFoundation/CoreAudio APIs |
| **Build Tools** | Xcode Command Line Tools + Homebrew | `cmake`, `sdl3`, `capstone`, `git` |
| **Game Edition** | *Burnout Paradise: The Ultimate Box* (PC **v1.1.0.0**, 32-bit) | Must contain an **unpacked (non-DRM-wrapped)** 32-bit `BurnoutParadise.exe` whose PE entry point is directly in `.text` (`0x009AA265`), plus `SHADERS.BNDL`, `SOUND/`, `VEHICLES/`, `GUIAPT/`, etc. *(Note: no official retail or storefront release shipped unpacked out of the box; BPRecomp intentionally does not include DRM-unpacking/bypass logic.)* |
| **Not Supported** | *Burnout Paradise Remastered* (64-bit), PC v1.0.0.0, DRM-wrapped `.exe` (Steam `.bind` SteamStub, SecuROM, Origin/EA App wrappers) | `install.sh` and `bp_recomp` detect and reject these upfront before compiling |

---

## Method 1: One-Command Quick Install (Recommended)

Open **Terminal** and paste:

```bash
curl -fsSL https://raw.githubusercontent.com/miloshimself/BPRecomp/main/install.sh | bash
```

### What `install.sh` Does Automatically
1. **Verifies your Mac**: Confirms Apple Silicon (`arm64`) and macOS 14+.
2. **Checks prerequisites**: Verifies Xcode Command Line Tools (opening macOS's native install dialog if missing) and auto-installs missing Homebrew packages (`cmake`, `sdl3`, `capstone`, `git`).
3. **Clones `BPRecomp`**: Clones (or updates) the repository in `~/BPRecomp`.
4. **Prompts for your PC game folder**: Opens a native **macOS Finder folder picker** (with Terminal drag-and-drop fallback) so you don't need to copy folders or type paths manually.
5. **Validates your PC copy upfront**: Verifies that `BurnoutParadise.exe` is an unpacked 32-bit PE32 v1.1.0.0 binary (not Remastered 64-bit or DRM-encrypted) and that required folders (`SOUND`, `SOUND/AEMS`, `VEHICLES`, `GUIAPT`) and `SHADERS.BNDL` are present.
6. **Recompiles & builds natively**: Runs `bp_recomp` and `bp_recomp_aems`, then compiles the native ARM64 game across all CPU cores (`-j$(sysctl -n hw.ncpu)`).
7. **Packages a self-contained app**: Builds **`Burnout Paradise - The Ultimate Box.app`** with your game files bundled inside `Contents/Resources/game` (using APFS copy-on-write cloning when on the same volume, taking near-zero extra disk space).
8. **Optional `/Applications` install & launch**: Prompts to install the app directly into `/Applications` and launch it immediately.

---

## Method 2: Local Clone Install

If you prefer inspecting the code before running the installer:

```bash
git clone https://github.com/miloshimself/BPRecomp.git
cd BPRecomp
./install.sh
```

Or pass your PC game directory directly on the command line (skipping the Finder picker):

```bash
./install.sh "/path/to/Burnout Paradise - The Ultimate Box"
```

To verify your PC game files without building:

```bash
./install.sh --validate-only "/path/to/Burnout Paradise - The Ultimate Box"
```

---

## Method 3: Manual Developer Build

### 1. Install Prerequisites

```bash
xcode-select --install
brew install cmake sdl3 capstone
```

### 2. Place Your Game Files

Copy your *Burnout Paradise: The Ultimate Box* (PC v1.1.0.0) installation into `game/` at the repository root:

```text
BPRecomp/
├── game/
│   ├── BurnoutParadise.exe
│   ├── Burnout.ico
│   ├── SHADERS.BNDL
│   ├── SOUND/
│   │   └── AEMS/
│   ├── VEHICLES/
│   ├── GUIAPT/
│   └── ... (all remaining original game files and directories)
```

### 3. Build the Static Recompiler Tools

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target bp_recomp bp_recomp_aems -j$(sysctl -n hw.ncpu)
```

### 4. Statically Recompile the Game & AEMS Audio DSP Modules

```bash
./build/recompiler/bp_recomp game/BurnoutParadise.exe --emit-dir generated
./build/recompiler/bp_recomp_aems game/BurnoutParadise.exe game generated/recomp_aems.c
```

This generates 128 chunked C source files (`generated/recomp_000.c` – `recomp_127.c`), `generated/recomp_aems.c` (24 audio DSP modules), `generated/func_table.c`, `generated/iat_table.c`, `generated/recomp_funcs.h`, and `generated/sources.cmake`.

### 5. Build the Native ARM64 Game Binary

Reconfigure CMake so it detects `generated/sources.cmake`, then compile `BurnoutParadise`:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target BurnoutParadise -j$(sysctl -n hw.ncpu)
```

### 6. Package the macOS Application Bundle

```bash
# Self-contained bundle (bundles game/ into Contents/Resources/game via APFS clone):
./tools/package_app.sh --bundle-game game

# Or lightweight bundle (reads game/ from the folder next to the .app):
./tools/package_app.sh
```

Launch the packaged app:

```bash
open "Burnout Paradise - The Ultimate Box.app"
```

---

## Installer CLI Reference (`install.sh`)

| Flag | Description |
|---|---|
| `<path>` / `--game-dir <path>` | Path to your *Burnout Paradise: The Ultimate Box* PC installation folder |
| `--install-dir <path>` | Destination clone directory when run remotely via `curl` (default: `~/BPRecomp`) |
| `--bundle-game` | Bundle game files inside `.app/Contents/Resources/game` *(default; self-contained app)* |
| `--no-bundle-game` | Keep game files external and save their path to `~/Library/Application Support/BurnoutParadise/game_path.txt` |
| `--applications` | Automatically copy the built `.app` into `/Applications` without prompting |
| `--no-applications` | Skip installing into `/Applications` |
| `--validate-only` | Run system & PE32/asset validation only, then exit without building |
| `-h`, `--help` | Show installer usage help |

---

## App Bundle Packaging (`tools/package_app.sh`)

`tools/package_app.sh` creates a signed macOS `.app` bundle with bundled `libSDL3.0.dylib`, multi-resolution `BurnoutParadise.icns` generated from your `Burnout.ico`, camera permissions (`NSCameraUsageDescription`), Retina metadata (`NSHighResolutionCapable`), and ad-hoc Apple Silicon code signing.

| Flag | Description |
|---|---|
| `--bundle-game [dir]` | Copy/APFS-clone game files into `Contents/Resources/game` (defaults to `./game`) |
| `--game-dir <dir>` | Directory to search for `Burnout.ico` without bundling the full game folder |
| `--output <App.app>` / `-o` | Custom output path for the `.app` bundle |

### Bundle Layout

```text
Burnout Paradise - The Ultimate Box.app/
└── Contents/
    ├── Info.plist
    ├── MacOS/
    │   └── BurnoutParadise          # Native ARM64 Mach-O executable
    ├── Frameworks/
    │   └── libSDL3.0.dylib          # Relocated via @executable_path/../Frameworks/
    └── Resources/
        ├── BurnoutParadise.icns     # Multi-res icon converted from Burnout.ico
        └── game/                    # Optional bundled game data (--bundle-game)
```

---

## How Game Data Discovery Works

When `Burnout Paradise - The Ultimate Box.app` launches, [runtime/launcher/main.cpp](../runtime/launcher/main.cpp) locates `BurnoutParadise.exe` in the following strict precedence order:

1. Explicit CLI flag: `--game-dir <path>`
2. Inside the `.app` bundle: `<App>.app/Contents/Resources/game/`
3. Next to the `.app` bundle: `<AppParent>/game/`
4. Next to the executable binary: `<ExeDir>/game/`
5. Current working directory: `./game/`
6. Application Support directory: `~/Library/Application Support/BurnoutParadise/game/`
7. Remembered user path: `~/Library/Application Support/BurnoutParadise/game_path.txt`
8. **Interactive fallback**: If none of the above contain `BurnoutParadise.exe`, a native macOS `NSAlert` + `NSOpenPanel` dialog opens so you can select your PC folder once and remember it automatically.

---

## Controls, Display Modes & Configuration

### Display & Retina Resolution
- On first boot, BPRecomp queries macOS's native backing pixel resolution and initializes `Config.ini` at your display's full Retina resolution (e.g., `3456×2234` on a 16-inch MacBook Pro).
- All standard and native Retina display modes are dynamically enumerated inside the in-game **Graphics Settings** menu.
- The game launches **fullscreen by default** and locks to a microsecond-accurate **60.00 Hz** simulation/render cadence via a hybrid `mach_wait_until` pacer (matching Criterion's physics tick rate on 60 Hz and 120 Hz ProMotion displays alike).

### Shortcuts & Launch Flags

| Shortcut / Flag | Behavior |
|---|---|
| `Cmd + F` or `Option + Enter` | Toggle Fullscreen / Windowed mode |
| `Cmd + Q` | Quit cleanly |
| `Cmd + Shift + D` | Capture a live single-frame D3D9/Metal render-pass inspection dump |
| `Cmd + Shift + P` | Capture a 120-frame Mach CPU + 500 Hz hotspot performance report |
| `--windowed` / `-w` | Start in windowed mode (equivalent to `BP_WINDOWED=1`) |
| `--fullscreen` / `-f` | Start in fullscreen mode (default) |
| `--game-dir <path>` | Override the game data directory for this launch |

### Savegames, Config & Cache Location

All user-writable data is stored natively in macOS Application Support:

```text
~/Library/Application Support/BurnoutParadise/
├── Config.ini          # Graphics, audio, and display settings
├── Profile.BurnoutParadiseSave   # Savegame profile
├── ShaderCache.bph6    # Compiled Metal shader cache (auto-migrated on version bumps)
├── game_path.txt       # Optional remembered path to external game folder
└── FrameDumps/         # Output directory for Cmd+Shift+D and Cmd+Shift+P diagnostics
```

---

## Troubleshooting

| Symptom / Error | Cause | Fix |
|---|---|---|
| `This executable is 64-bit (likely Burnout Paradise Remastered)` | You pointed the installer to *Burnout Paradise Remastered* | BPRecomp requires the original 32-bit *Burnout Paradise: The Ultimate Box* (PC v1.1.0.0) |
| `The entry point (0x...) is in section '.bind', not .text` | DRM-wrapped executable (such as the Steam edition's SteamStub `.bind` wrapper, SecuROM, or Origin/EA App DRM) | BPRecomp requires an unpacked 32-bit PC v1.1.0.0 `BurnoutParadise.exe` with its entry point inside `.text` (`0x009AA265`). No official storefront release shipped unpacked out of the box, and BPRecomp intentionally does not include DRM-unpacking or bypass logic |
| `BurnoutParadise.exe does not match the expected PC v1.1.0.0 binary layout` | Older PC v1.0.0.0 patch or DRM-encrypted/packed executable | Update your PC copy to v1.1.0.0 and ensure the executable is unpacked |
| `Missing required subdirectories: SOUND, VEHICLES, GUIAPT` | Incomplete folder or wrong subfolder selected | Select the root PC installation directory containing `BurnoutParadise.exe` and asset folders |
| `Homebrew was not found` | Homebrew is not installed or not initialized | Install Homebrew from [brew.sh](https://brew.sh), then re-run `install.sh` |
| `Xcode Command Line Tools are required` | Apple's `clang` toolchain is not installed | Complete the macOS popup triggered by `xcode-select --install`, then re-run `install.sh` |
| Webcam not detected for Driver's License / Mugshots | macOS Camera permission was denied or revoked | Enable camera access for **Burnout Paradise** in **System Settings → Privacy & Security → Camera**, then relaunch |
| Controller / Gamepad not responding | Connected after boot or OS Bluetooth permission | Connect your Xbox/PlayStation/MFi controller before entering gameplay; verify it appears in macOS **System Settings → Game Controllers** |
| Corrupted or stale shader cache after pulling updates | Old cache artifact from an experimental build | Delete `~/Library/Application Support/BurnoutParadise/ShaderCache.*` (normal updates auto-migrate via `BPH6` header magic) |
| Want to reset remembered external game folder | Moved your external PC game directory | Delete `~/Library/Application Support/BurnoutParadise/game_path.txt` and relaunch the app to pick the new folder |
