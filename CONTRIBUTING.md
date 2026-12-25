# Contributing to BPRecomp

Thank you for your interest in contributing to **BPRecomp**! Contributions are welcome across the static recompiler, Metal renderer, HLSL→MSL transpiler, Win32/Audio/Input/Video HLE layers, documentation, and testing on diverse Apple Silicon Macs and controllers.

---

## Strict Bring Your Own Copy (BYOC) & IP Policy

To keep this project legal and sustainable, **every pull request and issue must strictly follow these rules**:

- **Never commit copyrighted game assets**: No `.exe`, `.dll`, `.BUNDLE`, `.BNDL`, `.BIN`, `.SND`, `.BIK`, `.DDS`, `.ico`, `.icns`, or extracted game strings/textures/shaders.
- **Never commit generated recompiled code**: `generated/` and any C/C++ output produced by `bp_recomp` or `bp_recomp_aems` must never be committed.
- **Never share links to pirated copies or repacks**: Issues, PRs, and discussions must assume users supply their own legally owned copy of *Burnout Paradise: The Ultimate Box* (PC v1.1.0.0).
- **Clean-room runtime & tooling only**: All contributions must be original code implementing clean-room Win32/DirectX/audio/input/video APIs or general static recompilation logic.

---

## Development Setup

1. Clone the repository and place your legally owned PC v1.1.0.0 copy in `game/` (gitignored).
2. Run the standard build once via `./install.sh --no-applications --no-bundle-game game` or follow the [Manual Developer Build](docs/INSTALLATION.md#method-3-manual-developer-build).
3. For fast incremental runtime iteration (only recompiles changed C++/ObjC++ runtime files in ~3–5 seconds):
   ```bash
   cmake --build build --target BurnoutParadise -j$(sysctl -n hw.ncpu)
   ./tools/package_app.sh
   ```

---

## Engineering & Code Quality Standards

- **Zero compiler warnings**: All targets (`bp_recomp`, `bp_recomp_aems`, `BurnoutParadise`, `verify_shaders`) must compile cleanly with **0 warnings** (`-Wall -Wextra -Wno-unused-parameter`).
- **Objective-C++ ARC**: `.mm` files using Foundation/Cocoa/Metal/AVFoundation (`d3d9_metal.mm`, `webcam_avfoundation.mm`, `macos_dialogs.mm`, `verify_shaders.mm`) use Automatic Reference Counting (`-fobjc-arc`).
- **Verify shader changes**: Any edit to `runtime/d3d9/d3dx_hlsl_to_msl.cpp` or shader bindings in `d3d9_metal.mm` must pass:
  ```bash
  cmake --build build --target verify_shaders -j$(sysctl -n hw.ncpu)
  ./build/verify_shaders game
  ```
  Expect **1,000 / 1,000** shaders passing and **436 / 436** VS→PS varying pairs matching.
- **Verify performance changes with real 3D telemetry**: Never guess at performance fixes — capture before/after `Cmd + Shift + P` reports in the live 3D world (Paradise City, not the intro video) and include the measured delta in your PR description.
- **Verify visual changes in the 3D world**: Use `Cmd + Shift + D` to inspect render targets and verify 0 fallback shaders and 0 sampler anomalies.
- **Preserve emitter parity**: If you optimize a recompiled function manually while testing in `generated/`, make sure the optimization is cleanly emitted by `recompiler/src/emitter.cpp` so all users building from source benefit automatically.

---

## Reporting Bugs

When opening an issue, please include:
1. **Mac model & chip** (e.g., MacBook Pro M3 Pro, Mac mini M1) and **macOS version**.
2. **Display setup** (built-in Retina, external monitor, refresh rate, fullscreen vs windowed).
3. **Controller / peripheral** (if input- or webcam-related).
4. **Reproduction steps** and whether the issue happens consistently.
5. **Diagnostic output** (optional, very helpful):
   - Graphics glitches: `frame_log.txt` summary or screenshots from `Cmd + Shift + D` (never upload raw game textures or assets).
   - Performance / stutter: the text report from `Cmd + Shift + P` (`perf_frame_<N>.txt`).
   - Crashes / unimplemented APIs: terminal output with `BP_AUDIT=1`.
