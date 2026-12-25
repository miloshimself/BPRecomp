# Diagnostics, Verification & Performance Guide

BPRecomp includes built-in, **zero-overhead** diagnostic, frame-inspection, and kernel-level profiling tools designed to verify graphics parity and CPU/GPU efficiency in the live 3D world.

---

## 1. Environment Variables & In-Game Hotkeys

All diagnostic tools have **0% runtime overhead** when disabled.

### In-Game Diagnostic Hotkeys

| Shortcut | Tool | Output Location |
|---|---|---|
| `Cmd + Shift + D` | **Live Frame & Render-Pass Inspector** — dumps every draw/clear/stretch call, shader labels, live sampler/render states, intermediate render-target PNGs, final backbuffer PNG, and automated anomaly checks for the next frame | `~/Library/Application Support/BurnoutParadise/FrameDumps/frame_<N>/` |
| `Cmd + Shift + P` | **Live 120-Frame Mach Profiler + 500 Hz ON-CPU Hotspot Sampler** — records FPS, frame-time percentiles, frame-budget breakdown, Metal bind/bandwidth counters, per-thread Mach CPU% with Criterion engine thread names, and resolved top ON-CPU C/x86 functions | `~/Library/Application Support/BurnoutParadise/FrameDumps/perf_frame_<N>.txt` |

### Environment Variables

| Variable | Values | Purpose |
|---|---|---|
| `BP_WINDOWED` | `1` | Launch in windowed mode instead of fullscreen (same as `--windowed`) |
| `BP_PERF` | `1` | Continuously print rolling 120-frame performance summaries to `stderr` |
| `BP_AUDIT` | `1` | Log every unique Win32 IAT, COM vtable, and dynamic `GetProcAddress` call on first invocation (`[AUDIT]`) |
| `BP_INSPECT_FRAME` | `<frame_number>` | Automatically trigger the Live Frame Inspector at exact frame `#N` |
| `BP_DUMP_FRAME_DIR` | `<path>` | Periodically export backbuffer PNGs to `<path>` for visual regression testing |
| `BP_DUMP_START` / `BP_DUMP_END` / `BP_DUMP_STEP` | `<uint64>` | Frame range and stride for `BP_DUMP_FRAME_DIR` |
| `BP_TRACE_VFS` | `1` | Log every virtual filesystem file resolution to `stderr` |
| `BP_ALLOW_EA_DNS` | `1` | Allow DNS lookups to legacy EA domains (by default, dead legacy EA endpoints fail fast while `/etc/hosts` community revival servers remain reachable) |

---

## 2. Live Frame & Render-Pass Inspector (`Cmd + Shift + D`)

Pressing **`Cmd + Shift + D`** anywhere in gameplay captures a complete forensic snapshot of the next rendered frame inside `~/Library/Application Support/BurnoutParadise/FrameDumps/frame_<N>/`:

- **`frame_log.txt`**: Ordered trace of every `Clear`, `SetRenderTarget`, `StretchRect`, `DrawPrimitive*`, and `DrawIndexedPrimitive*` call with human-readable shader labels, active render states (`SRGBWRITEENABLE`, `POINTSIZE`, `DEPTHBIAS`, blend/cull/depth flags), and active sampler bindings (`MAXMIPLEVEL`, `MIPMAPLODBIAS`, filter/address modes).
- **Intermediate & Final PNGs**: GPU readback of intermediate render targets (shadow cascades, reflection cubemap faces, HDR scene, bloom passes) and the final backbuffer PNG via CoreGraphics/ImageIO.
- **Automated Parity Checks**: Automatically flags fallback shaders, unbound samplers, unexpected `MAXMIPLEVEL` clamps, or missing render targets.

---

## 3. Live 120-Frame Mach Profiler & 500 Hz PC Sampler (`Cmd + Shift + P`)

Pressing **`Cmd + Shift + P`** captures a 2-second (120-frame) hardware-accurate performance profile with **zero overhead outside the 2-second capture window**:

1. **Frame Pacing & Percentiles**: Exact `FPS`, `avg`, `p50`, `p95`, `p99`, and `max` frame times measured with `mach_absolute_time()`.
2. **Main Thread Frame Budget**: Splits each 16.67 ms frame into:
   - `game_cpu` (recompiled simulation & render queue building)
   - `d3d9_metal_encode` (Metal command encoding)
   - `present_gpu_wait` (drawable / GPU completion wait)
   - `pacer_0pct_sleep` (idle time spent at 0% CPU inside `mach_wait_until()`)
3. **Metal Efficiency Counters**: Draws/frame, constant buffer KB/frame (uploads vs dirty-skipped), PSO binds/frame, DepthStencil binds/frame, and texture binds/frame.
4. **Per-Thread Mach CPU%**: Queries kernel `task_threads` + `THREAD_BASIC_INFO` and annotates every Mach thread ID with its exact Criterion engine name captured from `RaiseException(0x406D1388)` (`BP_Render_Main`, `RWAudioCore Dac`, `DispatchThread`, `Job Manager - Job Thread`, `CoreAudio_Mix`, `CgsFileSystem:p_hdd`).
5. **500 Hz ON-CPU PC Hotspot Sampler**: Suspends only actively running threads (`TH_STATE_RUNNING`) for ~2 µs per sample to read `ARM_THREAD_STATE64` PCs, resumes immediately, and resolves exact function symbols via `dladdr()` after the window completes — producing both a global Top 15 and per-thread Top 5 ON-CPU function breakdown.

---

## 4. Measured Live 3D World Performance Architecture

The table below reflects real live 1920×1080 Paradise City 3D world telemetry captured via `Cmd + Shift + P` on Apple M4 Pro:

| Metric | Live 3D World Measurement | Engineering Notes |
|---|---|---|
| **Frame Rate** | **59.97 – 60.00 FPS** | Locked to Criterion's 60 Hz physics tick |
| **Frame Pacing (`avg` / `p95` / `p99`)** | **16.67 ms / 16.93 ms / 16.98 ms** | Hybrid `mach_wait_until` + 0.35 ms micro-spin tail |
| **Draw Calls / Frame** | **3,039 – 5,045 draws/frame** | Full Paradise City traffic, shadows, reflections, sky, HUD |
| **Main-Thread Game CPU** | **3.01 – 4.07 ms / frame** | ~18–24% of the 16.67 ms budget |
| **Metal Draw Encoding** | **0.41 – 0.61 ms / frame** | ~0.12 µs per Metal draw call |
| **Idle 0%-CPU Pacer Sleep** | **12.0 – 13.2 ms / frame** | >72% of main-thread frame time asleep at 0% CPU |
| **Metal PSO Bind Reduction** | **~95.4% skipped** (`~210` binds for `~4,600` draws) | Per-pass state shadowing & dirty-flag caching |
| **Metal DepthStencil Reduction** | **~99.3% skipped** (`~30` binds for `~4,600` draws) | Per-pass state shadowing |
| **Constant Buffer Bandwidth** | **~1.5 – 2.3 MB/frame** (~94% cut from ~38 MB/f) | `max_const_reg` trimming + byte-diff dirty tracking |

### Key Performance Optimizations Built Into BPRecomp
- **Hybrid `mach_wait_until` 60 Hz Frame Pacer** ([kernel32.cpp](../runtime/win32/kernel32.cpp)): Eliminates Criterion's 100%-CPU QPC busy-wait on 120 Hz ProMotion and windowed displays.
- **Per-Handle Synchronization Mutexes & CVs** ([win32_common.h](../runtime/win32/win32_common.h), [kernel32.cpp](../runtime/win32/kernel32.cpp)): Eliminates global lock contention and thread thundering herds across all ~20 guest threads.
- **Job Manager Idle Wakeup Tuning & Adaptive `Sleep(0)`** ([kernel32.cpp](../runtime/win32/kernel32.cpp)): Cuts idle `Job Thread` polling wakeups by 10× without adding job latency (`SetEvent` still wakes in `<5 µs`), and backs off tight `Sleep(0)` spin loops after 4 `sched_yield()`s.
- **Native Apple Silicon CRT & NEON Audio DSP Fast Paths** ([emitter.cpp](../recompiler/src/emitter.cpp)): Replaces emulated x86 `memset`/`memmove` and `RWAudioCore` float scale/mix-add loops with hardware-accelerated native code, alongside `-O3` on hot recompiled chunks and all runtime libraries.
- **Lock-Free AEMS Audio Dispatch Cache** ([dispatch.cpp](../runtime/cpu/dispatch.cpp)): 256-entry atomic cache in front of relocated AEMS DSP lookups.

---

## 5. Automated Verification Tools

| Tool | Build & Run Command | Purpose |
|---|---|---|
| **`verify_shaders`** | `cmake --build build --target verify_shaders -j$(sysctl -n hw.ncpu) && ./build/verify_shaders game` | Verifies all 1,000 HLSL→MSL shaders & 436 VS→PS pairs compile cleanly on your Mac's Metal GPU |
| **`install.sh --validate-only`** | `./install.sh --validate-only game` | Verifies Apple Silicon, macOS version, Xcode CLT, PE32 v1.1.0.0 binary layout, and required asset directories |
| **`profile_x86`** | `cmake --build build --target profile_x86 && ./build/profile_x86 game/BurnoutParadise.exe` | Capstone-based static x86 instruction inventory profiler |
