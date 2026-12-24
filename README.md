# BPRecomp — Burnout Paradise: The Ultimate Box (Native macOS Static Recompilation)

![Burnout Paradise running natively on macOS Retina display](docs/gameplay.png)

> [!IMPORTANT]
> **Bring Your Own Copy (BYOC) — Legal Notice**
>
> This repository contains **only** the static x86-to-C recompiler, HLSL-to-Metal shader transpiler, and native macOS runtime/HLE layer. **No copyrighted game assets, original executables, shaders, audio, video, or binaries from *Burnout Paradise: The Ultimate Box* are included in this repository.**
>
> To build and run the game, you **must** supply your own legally owned Windows PC copy of *Burnout Paradise: The Ultimate Box* (PC v1.1.0.0).

---

## Project Status

**Work in Progress — Mostly Working!**

From our testing on Apple Silicon (macOS 14+), **most of the game is working and playable**:

- **Full 3D gameplay & rendering** via a custom Direct3D 9 → **Apple Metal** backend and HLSL Shader Model 3.0 → MSL transpiler
- **Native macOS Retina resolution support** (automatically detects and exposes native Retina display modes, launching fullscreen at native resolution by default)
- **Complete audio & soundtrack** via CoreAudio (48 kHz mixing, SNS streams, and statically recompiled AEMS audio DSP modules)
- **Intro & in-game FMV video playback**
- **Savegames & profile persistence** (`~/Library/Application Support/BurnoutParadise`)
- **Keyboard, mouse, and controller support** via SDL3 (DirectInput8 + XInput + Force Feedback)
- **Native macOS webcam support** via AVFoundation (works for Driver's License photos and Mugshots)
- **Locked 60 FPS** native Apple Silicon ARM64 execution (no Rosetta, Wine, CrossOver, or emulation layer)

Because this is still a **work in progress**, you may still encounter occasional bugs, edge cases, or unpolished behavior (especially in online/EA server features or niche hardware configurations).

---

## Requirements

- **Mac with Apple Silicon** (M1 / M2 / M3 / M4 series) running **macOS 14.0 (Sonoma) or later**
- **Xcode Command Line Tools**
- **Homebrew** with `cmake`, `sdl3`, and `capstone`
- **Your own legally owned PC copy** of *Burnout Paradise: The Ultimate Box* (v1.1.0.0)

---

## Easy Installation & Build Guide

### 1. Install Build Prerequisites

Install Xcode Command Line Tools (if not already installed) and the required Homebrew packages:

```bash
xcode-select --install
brew install cmake sdl3 capstone
```

### 2. Clone the Repository

```bash
git clone https://github.com/miloshimself/BPRecomp.git
cd BPRecomp
```

### 3. Add Your Own Game Files

Copy the contents of your legally owned *Burnout Paradise: The Ultimate Box* PC installation into a folder named `game/` inside the repository root:

```text
BPRecomp/
├── game/
│   ├── BurnoutParadise.exe
│   ├── Burnout.ico
│   ├── SOUND/
│   ├── VEHICLES/
│   ├── UI/
│   └── ... (all other original game files and folders)
├── recompiler/
├── runtime/
└── tools/
```

### 4. Build the Static Recompiler Tools

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target bp_recomp bp_recomp_aems -j$(sysctl -n hw.ncpu)
```

### 5. Recompile Your Game Binary

Run the static recompiler on your `BurnoutParadise.exe` and AEMS audio DSP modules to generate native C sources locally in `generated/`:

```bash
./build/recompiler/bp_recomp game/BurnoutParadise.exe --emit-dir generated
./build/recompiler/bp_recomp_aems game/BurnoutParadise.exe game generated/recomp_aems.c
```

### 6. Build the Native macOS Game & App Bundle

Reconfigure CMake so it picks up `generated/`, compile the native ARM64 executable, and package the standalone `.app` bundle:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target BurnoutParadise -j$(sysctl -n hw.ncpu)
./tools/package_app.sh
```

### 7. Play!

Double-click **`Burnout Paradise - The Ultimate Box.app`** in Finder, or launch it from Terminal:

```bash
open "Burnout Paradise - The Ultimate Box.app"
```

> [!TIP]
> The app automatically discovers `game/` when it sits next to `Burnout Paradise - The Ultimate Box.app`, or you can move `game/` inside `Burnout Paradise - The Ultimate Box.app/Contents/Resources/game` to create a completely self-contained macOS app bundle you can drag into `/Applications`.

---

## Controls, Shortcuts & Launch Options

| Shortcut / Flag | Action |
|---|---|
| `Cmd + F` or `Option + Enter` | Toggle Fullscreen / Windowed mode |
| `Cmd + Q` | Quit |
| `--windowed` / `-w` | Launch in windowed mode |
| `--fullscreen` / `-f` | Launch in fullscreen mode (default) |
| `--game-dir <path>` | Specify a custom path to your `game/` directory |

### Savegames & Configuration

Savegames and `Config.ini` are stored in:

```text
~/Library/Application Support/BurnoutParadise/
```

### Developer & Diagnostic Tools

- **`Cmd + Shift + D`**: Captures a live single-frame D3D9/Metal render pass & intermediate render-target inspection dump to `~/Library/Application Support/BurnoutParadise/FrameDumps/`.
- **`Cmd + Shift + P`**: Captures a 120-frame Mach per-thread CPU, frame-pacing, and 500 Hz ON-CPU hotspot report to `~/Library/Application Support/BurnoutParadise/FrameDumps/`.
- **`verify_shaders`**: Automated Metal shader verification tool (`cmake --build build --target verify_shaders && ./build/verify_shaders game`) that transpiles and compiles all game shaders on your Mac's GPU.

---

## Architecture Overview

- **[recompiler/](recompiler/)**: Custom 32-bit x86 (x86/x87/MMX/SSE/SSE2) static recompiler (`bp_recomp`) with PE32 loader, CFG & switch-table analyzer, C emitter, and relocated AEMS audio DSP module recompiler (`bp_recomp_aems`).
- **[runtime/cpu/](runtime/cpu/)**: Flat 4 GiB guest virtual address space, `X86Context`, and `O(1)` direct/indirect function & thunk dispatch.
- **[runtime/d3d9/](runtime/d3d9/)**: Direct3D 9 → Apple Metal renderer (`d3d9_metal.mm`) and HLSL SM3.0 → MSL transpiler (`d3dx_hlsl_to_msl.cpp`) supporting cascaded shadows, MRT, cubemaps, volume LUTs, sRGB views, and Retina backbuffers.
- **[runtime/win32/](runtime/win32/)**: Native macOS Win32 HLE layer (`kernel32`, `user32`/`gdi32`, `advapi32`/`shell32`/COM, `winmm`/Winsock2, and case-insensitive Windows VFS).
- **[runtime/audio/](runtime/audio/)**: DirectSound8 → Apple CoreAudio real-time mixer.
- **[runtime/input/](runtime/input/)**: DirectInput8 & XInput → SDL3 keyboard, mouse, gamepad, and Force Feedback bridge.
- **[runtime/video/](runtime/video/)**: DirectShow → Apple AVFoundation webcam bridge.
- **[tools/](tools/)**: Standalone `.app` packager (`package_app.sh`) and shader/binary verification tools.

---

## Legal Disclaimer

*Burnout Paradise* and *Burnout Paradise: The Ultimate Box* are trademarks of Electronic Arts Inc. and Criterion Games. This project is an independent, non-commercial technical preservation and compatibility project and is not affiliated with, endorsed by, or sponsored by Electronic Arts Inc. or Criterion Games.
