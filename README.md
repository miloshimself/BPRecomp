<div align="center">

# BPRecomp

### Native Apple Silicon (ARM64) Static Recompilation of *Burnout Paradise: The Ultimate Box*

![Platform](https://img.shields.io/badge/platform-macOS%2014%2B%20(Apple%20Silicon)-000000?logo=apple&logoColor=white)
![Graphics](https://img.shields.io/badge/graphics-Apple%20Metal-4A90E2)
![Language](https://img.shields.io/badge/code-C%2B%2B20%20%2F%20ObjC%2B%2B%20%2F%20C11-00599C)
![Status](https://img.shields.io/badge/status-Work%20in%20Progress%20(Playable)-2EA44F)
![BYOC](https://img.shields.io/badge/assets-Bring%20Your%20Own%20Copy-D97706)

<br/>

![Burnout Paradise running natively on macOS Retina display](docs/gameplay.png)

*Burnout Paradise: The Ultimate Box running natively on Apple Silicon at full macOS Retina resolution (3456×2234) via Metal — no Wine, no CrossOver, no Rosetta 2, no emulator.*

</div>

---

> [!IMPORTANT]
> **Bring Your Own Copy (BYOC) — Legal Notice**
>
> This repository contains **only** the original x86-to-C static recompiler, HLSL-to-Metal shader transpiler, and native macOS runtime/HLE layer. **No copyrighted game assets, original executables, shaders, audio, video, or binaries from *Burnout Paradise: The Ultimate Box* are included.**
>
> To build and play, you **must** supply your own legally owned Windows PC copy of ***Burnout Paradise: The Ultimate Box* (PC v1.1.0.0, 32-bit)** with an **unpacked (non-DRM-wrapped)** `BurnoutParadise.exe` whose PE entry point lies directly inside `.text` (`0x009AA265`). *(No official retail or storefront release shipped unpacked out of the box — retail discs used SecuROM, Steam uses SteamStub `.bind`, and Origin/EA App uses EA/Origin DRM. BPRecomp intentionally does not include DRM-unpacking/bypass logic or link to modified executables; DRM-wrapped binaries and Burnout Paradise Remastered 64-bit are not supported.)*

---

## Project Status & Compatibility

From our testing on Apple Silicon (macOS 14+), **most of the game is working and playable end-to-end**, though the project is still an **active work in progress** and edge cases may still occur.

| Subsystem | Status | Implementation |
|---|---|---|
| **CPU Execution** | Working | Ahead-of-time 32-bit x86/x87/MMX/SSE1–2 → C11 static recompilation compiled natively to ARM64 (0 unhandled mnemonics across ~1.96M instructions) |
| **Graphics & Shaders** | Working | Native Direct3D 9 → **Apple Metal** backend + HLSL SM3.0 → MSL transpiler (**1,000 / 1,000** shaders & **436 / 436** VS→PS pairs verified on Metal) |
| **Retina & Display Modes** | Working | Native **macOS Retina resolution** support, dynamic backing-pixel mode enumeration, fullscreen by default, locked **60.00 FPS** hybrid `mach_wait_until` pacing |
| **Audio & Soundtrack** | Working | DirectSound 8 → **CoreAudio** 48 kHz real-time mixer, SNS streaming, and statically recompiled **AEMS** audio DSP modules (24/24 modules) |
| **FMV Video Playback** | Working | Intro movie and in-game video playback |
| **Input & Controllers** | Working | DirectInput 8 + XInput → **SDL3** (keyboard with full icon mapping, mouse with cursor capture, Xbox/PlayStation/MFi controllers, steering wheels & Force Feedback) |
| **Webcam (Driver's License)** | Working | DirectShow → **AVFoundation** bridge (FaceTime HD, Continuity Camera & USB webcams for Driver's License photos and Mugshots) |
| **Savegames & Config** | Working | Persistent saves, profiles, `Config.ini`, and `BPH6` shader cache in `~/Library/Application Support/BurnoutParadise/` |
| **Online / Legacy EA Servers** | WIP / Limited | POSIX Winsock2 + overlapped socket I/O implemented; dead legacy EA endpoints fail fast (community revival servers supported via `/etc/hosts` or `BP_ALLOW_EA_DNS=1`) |

---

## Quick Install (One Command)

### Requirements
- **Mac with Apple Silicon** (M1 / M2 / M3 / M4 series) running **macOS 14.0 (Sonoma) or later**
- **Xcode Command Line Tools** (`xcode-select --install`) and **[Homebrew](https://brew.sh)**
- Your own legally owned PC copy of ***Burnout Paradise: The Ultimate Box* (v1.1.0.0, unpacked 32-bit `.exe` with entry point in `.text`)** — DRM-wrapped builds (Steam `.bind`, SecuROM, Origin/EA App) and *Remastered* (64-bit) are not supported out of the box, and BPRecomp does not include DRM-unpacking logic

### Install in One Step

Open **Terminal** and run:

```bash
curl -fsSL https://raw.githubusercontent.com/miloshimself/BPRecomp/main/install.sh | bash
```

The installer automatically:
1. Checks your Mac and installs any missing Homebrew build tools (`cmake`, `sdl3`, `capstone`, `git`).
2. Clones `BPRecomp` into `~/BPRecomp`.
3. Opens a **native macOS Finder dialog** to select your *Burnout Paradise: The Ultimate Box* PC folder (no manual copying or typing paths).
4. Validates your `BurnoutParadise.exe` (PC v1.1.0.0) and required game folders upfront before compiling.
5. Statically recompiles the game and AEMS audio DSP modules natively for ARM64, packages a **self-contained `Burnout Paradise - The Ultimate Box.app`** (using APFS copy-on-write cloning for near-zero extra disk space), and offers to install it into **`/Applications`** and launch it.

> [!TIP]
> Already cloned the repo? Run `./install.sh` (or `./install.sh "/path/to/Burnout Paradise"`). See [docs/INSTALLATION.md](docs/INSTALLATION.md) for all installer flags, troubleshooting, and manual build instructions.

<details>
<summary><strong>Manual Build Instructions (Developers)</strong></summary>

```bash
# 1. Install dependencies
xcode-select --install
brew install cmake sdl3 capstone

# 2. Clone and place your legally owned PC v1.1.0.0 files in ./game/
git clone https://github.com/miloshimself/BPRecomp.git
cd BPRecomp

# 3. Build static recompiler tools & recompile your game binary
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target bp_recomp bp_recomp_aems -j$(sysctl -n hw.ncpu)
./build/recompiler/bp_recomp game/BurnoutParadise.exe --emit-dir generated
./build/recompiler/bp_recomp_aems game/BurnoutParadise.exe game generated/recomp_aems.c

# 4. Build native ARM64 game & package self-contained macOS .app
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target BurnoutParadise -j$(sysctl -n hw.ncpu)
./tools/package_app.sh --bundle-game game
open "Burnout Paradise - The Ultimate Box.app"
```

</details>

---

## How It Works

```mermaid
flowchart LR
    EXE["BurnoutParadise.exe<br/>(User's PC v1.1.0.0)"] --> RECOMP["bp_recomp + bp_recomp_aems<br/>x86/x87/MMX/SSE → C11"]
    RECOMP --> CLANG["Apple Clang<br/>Native ARM64"]
    CLANG --> RUNTIME["Native macOS Runtime<br/>Metal · CoreAudio · SDL3<br/>AVFoundation · Win32 HLE"]
    RUNTIME --> APP["Burnout Paradise -<br/>The Ultimate Box.app"]
```

Instead of translating x86 machine code at runtime, **BPRecomp** lifts `BurnoutParadise.exe` and its 24 relocated AEMS audio DSP modules into portable C11 once on your Mac, compiles them natively to Apple Silicon ARM64 machine code, and links them directly against native macOS frameworks (**Metal**, **CoreAudio**, **SDL3**, **AVFoundation**, **Cocoa**, and POSIX sockets).

---

## Documentation

| Document | Audience | Contents |
|---|---|---|
| **[Installation & Troubleshooting](docs/INSTALLATION.md)** | Players & Developers | Requirements, quick/manual install, `install.sh` & `package_app.sh` CLI flags, game-data discovery precedence, Retina/config setup, and troubleshooting matrix |
| **[System Architecture](docs/ARCHITECTURE.md)** | Systems Engineers | End-to-end architecture diagram, static recompiler pipeline, AEMS DSP lifter, 4 GiB flat guest memory map, `O(1)` dispatch, Win32 HLE, concurrency & 60 Hz frame pacer |
| **[Graphics & Metal Pipeline](docs/GRAPHICS.md)** | Graphics Engineers | Direct3D 9 → Apple Metal renderer, HLSL SM3.0 → MSL transpiler, cascaded shadows, sRGB views, Retina HiDPI presentation, state shadowing, and `verify_shaders` |
| **[Diagnostics & Performance](docs/DIAGNOSTICS_AND_PERFORMANCE.md)** | Contributors & Power Users | Environment variables, `Cmd+Shift+D` Live Frame Inspector, `Cmd+Shift+P` 120-frame Mach profiler & 500 Hz PC sampler, live 3D benchmarks, and verification tools |
| **[Contributing Guide](CONTRIBUTING.md)** | Contributors | Strict BYOC/IP policy, coding standards, zero-warning & shader-verification gates, and bug-reporting checklist |

---

## Controls, Shortcuts & Saves

| Shortcut / CLI Flag | Action |
|---|---|
| `Cmd + F` or `Option + Enter` | Toggle Fullscreen / Windowed mode |
| `Cmd + Q` | Quit |
| `Cmd + Shift + D` | Capture a live D3D9/Metal Frame Inspector dump (`FrameDumps/frame_<N>/`) |
| `Cmd + Shift + P` | Capture a 120-frame Mach CPU + 500 Hz hotspot report (`FrameDumps/perf_frame_<N>.txt`) |
| `--windowed` / `-w` | Launch in windowed mode |
| `--fullscreen` / `-f` | Launch in fullscreen mode (default) |
| `--game-dir <path>` | Override the PC game directory path |

Savegames, `Config.ini`, and compiled shader caches live in:

```text
~/Library/Application Support/BurnoutParadise/
```

---

## Legal Disclaimer

*Burnout Paradise* and *Burnout Paradise: The Ultimate Box* are trademarks of Electronic Arts Inc. and Criterion Games. **BPRecomp** is an independent, non-commercial technical preservation and compatibility project and is not affiliated with, endorsed by, or sponsored by Electronic Arts Inc. or Criterion Games.
