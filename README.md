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
- **Xcode Command Line Tools** (`xcode-select --install`) and **[Homebrew](https://brew.sh)**
- **Your own legally owned PC copy** of *Burnout Paradise: The Ultimate Box* (PC v1.1.0.0 — **not** the 64-bit Remastered edition)

---

## Quick Install (Recommended — One Command)

Open **Terminal** and run:

```bash
curl -fsSL https://raw.githubusercontent.com/miloshimself/BPRecomp/main/install.sh | bash
```

The installer will automatically:
1. Check your Mac and install any missing Homebrew dependencies (`cmake`, `sdl3`, `capstone`).
2. Clone `BPRecomp` into `~/BPRecomp`.
3. Open a **macOS Finder folder picker** so you can select your *Burnout Paradise: The Ultimate Box* PC folder (no manual file copying required!).
4. Validate your `BurnoutParadise.exe` (PC v1.1.0.0) and game folders upfront.
5. Recompile the game natively for Apple Silicon, package a **self-contained `Burnout Paradise - The Ultimate Box.app`**, and offer to install it directly into **`/Applications`** and launch it!

> [!TIP]
> If you already cloned the repository locally, just run `./install.sh` (or `./install.sh "/path/to/Burnout Paradise"`). Use `./install.sh --no-bundle-game` if you prefer to keep the game files external instead of bundled inside the `.app`.

<details>
<summary><strong>Manual Build Instructions (for developers / advanced users)</strong></summary>

### 1. Install Build Prerequisites

```bash
xcode-select --install
brew install cmake sdl3 capstone
```

### 2. Clone the Repository & Add Your Game Files

```bash
git clone https://github.com/miloshimself/BPRecomp.git
cd BPRecomp
```

Copy your legally owned *Burnout Paradise: The Ultimate Box* (PC v1.1.0.0) installation into `game/` (containing `BurnoutParadise.exe`, `SHADERS.BNDL`, `SOUND/`, `VEHICLES/`, `GUIAPT/`, etc.).

### 3. Build the Recompiler & Recompile Your Game Binary

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target bp_recomp bp_recomp_aems -j$(sysctl -n hw.ncpu)
./build/recompiler/bp_recomp game/BurnoutParadise.exe --emit-dir generated
./build/recompiler/bp_recomp_aems game/BurnoutParadise.exe game generated/recomp_aems.c
```

### 4. Build the Native ARM64 Game & Package the App

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target BurnoutParadise -j$(sysctl -n hw.ncpu)
./tools/package_app.sh --bundle-game game
open "Burnout Paradise - The Ultimate Box.app"
```

</details>

---

## Controls, Shortcuts & Launch Options

| Shortcut / Flag | Action |
|---|---|
| `Cmd + F` or `Option + Enter` | Toggle Fullscreen / Windowed mode |
| `Cmd + Q` | Quit |
| `--windowed` / `-w` | Launch in windowed mode |
| `--fullscreen` / `-f` | Launch in fullscreen mode (default) |
| `--game-dir <path>` | Specify a custom path to your `game/` directory |

If you ever move the `.app` without bundling your game files inside it, launching the app will automatically show a native macOS Finder dialog letting you select your game folder and remember it.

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

- **[install.sh](install.sh)**: One-command macOS installer with dependency checks, Finder folder picker, upfront PE32/v1.1.0.0 validation, and `/Applications` setup.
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
