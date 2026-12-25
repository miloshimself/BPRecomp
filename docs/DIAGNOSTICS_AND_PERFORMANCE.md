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

The table below reflects live native Retina (**3456 × 2234**, High settings) Paradise City 3D world telemetry captured via `Cmd + Shift + P` on Apple M4 Pro:

| Metric | Live 3D World Measurement | Engineering Notes |
|---|---|---|
| **Resolution & Graphics** | **3456 × 2234 (Native Retina, High)** | 7.72M pixels/frame (4× 1080p) |
| **Frame Rate** | **59.94 – 60.02 FPS** | Locked to Criterion's 60 Hz physics tick |
| **Frame Pacing (`avg` / `p50` / `p95`)** | **16.66–16.68 ms / 16.63–16.67 ms / 16.93–17.18 ms** | Two-stage `QOS_CLASS_USER_INTERACTIVE` `mach_wait_until` pacer + `0.20 ms` `yield` tail |
| **Total Process CPU (all ~20 threads)** | **63.1 – 65.0%** (`66.2 – 68.3%` at `5.1k–5.6k` draws/f) | ~0.64 of 1 core (~4.5% of M4 Pro capacity), including 500 Hz sampler overhead |
| **Draw Calls / Frame** | **3,671 – 5,620 draws/frame** | Full Paradise City traffic, shadows, reflections, sky, HUD |
| **Main-Thread Game CPU (`BP_Render_Main`)** | **3.06 – 3.55 ms / frame** (`11.8 – 13.4%` CPU) | ~18–21% of the 16.67 ms budget |
| **Metal Draw Encoding** | **0.45 – 0.51 ms / frame** | ~0.09–0.12 µs per Metal draw call |
| **Idle 0%-CPU Pacer Sleep** | **12.59 – 13.15 ms / frame** | **76–79%** of main-thread frame time asleep at 0% CPU |
| **Audio Engine (`RWAudioCore Dac`)** | **9.4 – 12.0% CPU** | Down from `25–31%` via NEON DSP + local register promotion |
| **6× Job Manager Worker Threads** | **13.4 – 15.2% combined** (`2.0 – 2.7%` each) | Down from `~41%` combined |
| **Metal PSO Bind Reduction** | **~95.5% skipped** (`~191–213` binds for `~4,300–5,600` draws) | Per-pass state shadowing & dirty-flag caching |
| **Metal DepthStencil Reduction** | **~99.3% skipped** (`~28–33` binds per frame) | Per-pass state shadowing |
| **Constant Buffer Bandwidth** | **~1.9 – 2.6 MB/frame** (~94% cut from ~38 MB/f) | `max_const_reg` trimming + dirty-checked uploads |
| **Compiled ARM64 Binary Size** | **39 MB** (down from `50 MB`, `-22%`) | Global `-O3`, NEON SSE lifting, cached `g_mem`, local `SROA` register promotion |

### Key Performance Optimizations Built Into BPRecomp
- **Local Non-Escaping `X86Context` Register Promotion (`SROA` / `mem2reg`)** ([lifter.cpp](../recompiler/src/lifter.cpp), [aems_recomp.cpp](../recompiler/src/aems_recomp.cpp)): Promotes touched GPRs, EFLAGS, FPU, MMX, and XMM registers into a local non-escaping `X86Context` synced around external calls across **32,033 of 32,914 functions (97.3% of the game + all 24 AEMS audio DSP modules)**, letting LLVM keep x86 state in native ARM64 registers (`w0..w28`, `v0..v31`), eliminating 128-bit XMM store-to-load forwarding stalls, and dead-eliminating unused EFLAGS across entire functions.
- **Global 128-bit ARM64 NEON SSE Lifting & Cached `g_mem`** ([x86_context.h](../runtime/cpu/x86_context.h), [lifter_simd.cpp](../recompiler/src/lifter_simd.cpp), [emitter.cpp](../recompiler/src/emitter.cpp)): Lifts packed SSE/SSE2 instructions directly to 16-byte Clang vectors and bit-exact ARM64 NEON intrinsics, uses single-instruction `MOVSS`/`MOVSD`/`MOVD`/`MOVQ` vector initializers and a 4-instruction `bp_parity8` lookup, caches `uint8_t* __restrict _m = g_mem` per function to eliminate per-store global reloads, and compiles all 128 chunks + `recomp_aems.c` at `-O3`.
- **Zero-Overhead COM/IAT Dispatch & Lock-Free AEMS Cache** ([dispatch.h](../runtime/cpu/dispatch.h), [dispatch.cpp](../runtime/cpu/dispatch.cpp)): Routes captureless Win32/COM thunks directly through raw `BpFunc` pointers (zero `std::function` overhead) with direct table lookups in `bp_call_indirect`/`bp_jmp_indirect` and a 256-entry atomic cache for relocated AEMS DSP lookups.
- **Zero-ARC Metal Draw Path & TBDR Bandwidth Optimizations** ([d3d9_metal.mm](../runtime/d3d9/d3d9_metal.mm)): Uses `__unsafe_unretained` handles and cached `ring_ptr[3]` pointers in the per-draw loop (zero `objc_retain`/`objc_release` per draw), `setVertexBufferOffset:`/`setFragmentBufferOffset:` for constant/vertex ring updates, `MTLLoadActionDontCare` on full-target blits/presents, a hardware `MTLBlitCommandEncoder copyFromTexture:` fast path for 1:1 `StretchRect`, and early-out state/constant dirty checks.
- **Two-Stage `mach_wait_until` 60.00 Hz Frame Pacer & `GetTickCount` Busy-Wait Killer** ([kernel32.cpp](../runtime/win32/kernel32.cpp)): Promotes the pacer thread (`0x0083A3B7`) to `QOS_CLASS_USER_INTERACTIVE` and sleeps in coarse + adaptive halving stages down to a `0.20 ms` ARM64 `yield` tail for exact 60.00 Hz pacing on 120 Hz ProMotion displays; detects sustained same-millisecond `GetTickCount` spin loops (such as `AutosaveThread`) and sleeps at 0% CPU.
- **Per-Handle Synchronization & Job Manager Wakeup Tuning** ([win32_common.h](../runtime/win32/win32_common.h), [kernel32.cpp](../runtime/win32/kernel32.cpp)): Dedicated per-handle mutexes and condition variables eliminate global lock contention and thread thundering herds across ~20 guest threads; raises idle `Job Thread` fallback polling timeout (`1 ms → 10 ms`) while keeping `<5 µs` `SetEvent` wakeups, and backs off tight `Sleep(0)` spin loops after 4 `sched_yield()`s.
- **Native Apple Silicon CRT & NEON Hot-Path Emitters** ([emitter.cpp](../recompiler/src/emitter.cpp)): Replaces top profiled emulated loops (`memset`/`memmove`, `RWAudioCore` float scale/mix-add/linear resampler, EALayer3 polyphase synthesis filterbank & overlap-add, Job Manager `uint8↔float4` unpack/pack/blend, shader-constant gather, and 64-bit draw-key sorting) with bit-exact native C and ARM64 NEON implementations.

---

## 5. Automated Verification Tools

| Tool | Build & Run Command | Purpose |
|---|---|---|
| **`verify_shaders`** | `cmake --build build --target verify_shaders -j$(sysctl -n hw.ncpu) && ./build/verify_shaders game` | Verifies all 1,000 HLSL→MSL shaders & 436 VS→PS pairs compile cleanly on your Mac's Metal GPU |
| **`install.sh --validate-only`** | `./install.sh --validate-only game` | Verifies Apple Silicon, macOS version, Xcode CLT, PE32 v1.1.0.0 binary layout, and required asset directories |
| **`profile_x86`** | `cmake --build build --target profile_x86 && ./build/profile_x86 game/BurnoutParadise.exe` | Capstone-based static x86 instruction inventory profiler |
