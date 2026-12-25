# System Architecture — Static Recompiler & Native macOS Runtime

**BPRecomp** executes *Burnout Paradise: The Ultimate Box* (PC v1.1.0.0, 32-bit x86) natively on Apple Silicon (ARM64) macOS with **no dynamic binary translation, no Rosetta 2, no Wine/CrossOver, and no x86 VM**.

Instead, the original x86 binary and its relocated AEMS audio DSP modules are statically lifted into portable C11 ahead of time, compiled directly to ARM64 machine code by Apple Clang (`-O2`/`-O3`), and linked against a custom ~19,000-line native macOS runtime implementing Win32, Direct3D 9 (Metal), DirectSound 8 (CoreAudio), DirectInput 8 / XInput (SDL3), DirectShow (AVFoundation), and Winsock2 (POSIX).

---

## High-Level System Overview

```mermaid
flowchart TB
    subgraph BuildTime["Ahead-of-Time Static Recompilation (User's Mac)"]
        EXE["User's BurnoutParadise.exe (PE32 x86)"] --> RECOMP["bp_recomp<br/>PE Loader → CFG/Switch Analyzer → x86/x87/MMX/SSE Lifter"]
        AEMS["User's SOUND/AEMS/*.BUNDLE (24 DSP modules)"] --> ARECOMP["bp_recomp_aems<br/>BND2/zlib Extractor → Reloc Patcher → Lifter"]
        RECOMP --> GEN["generated/recomp_000..127.c<br/>func_table.c + iat_table.c"]
        ARECOMP --> GENAEMS["generated/recomp_aems.c"]
        GEN --> CLANG["Apple Clang (ARM64 -O2/-O3)"]
        GENAEMS --> CLANG
    end

    subgraph Runtime["Native macOS ARM64 Runtime (~19k LOC)"]
        CPU["CPU & Memory Core<br/>4 GiB Flat Guest VA + O(1) Dispatch"]
        WIN32["Win32 HLE<br/>kernel32 / user32 / gdi32 / advapi32 / shell32 / COM / ws2_32 / VFS"]
        GFX["D3D9 → Apple Metal<br/>d3d9_metal.mm + HLSL SM3.0→MSL Transpiler"]
        AUD["DirectSound8 → CoreAudio<br/>48 kHz Real-Time Mixer"]
        INP["DirectInput8 & XInput → SDL3<br/>Keyboard / Mouse / Gamepad / FFB"]
        VID["DirectShow → AVFoundation<br/>Native macOS Webcam Bridge"]
    end

    CLANG --> APP["Burnout Paradise - The Ultimate Box.app<br/>(Native ARM64 Mach-O)"]
    CPU --> APP
    WIN32 --> APP
    GFX --> APP
    AUD --> APP
    INP --> APP
    VID --> APP
```

---

## Codebase Structure & Metrics

The entire public repository comprises **~23,400 lines** of original source code across four clean top-level components:

| Directory | Responsibility | Key Files | Approximate Size |
|---|---|---|---|
| [`recompiler/`](../recompiler/) | Ahead-of-time 32-bit x86 → C static recompiler + AEMS DSP module recompiler | `pe_image.cpp`, `cfg_analyzer.cpp`, `lifter*.cpp`, `emitter.cpp`, `aems_recomp.cpp` | ~3,600 LOC |
| [`runtime/cpu/`](../runtime/cpu/) | 4 GiB flat guest address space, `X86Context`, `O(1)` dispatch & thunk routing | `memory.cpp`, `dispatch.cpp`, `x86_context.h` | ~1,600 LOC |
| [`runtime/d3d9/`](../runtime/d3d9/) | Direct3D 9 → Apple Metal renderer & HLSL SM3.0 → MSL transpiler | `d3d9_metal.mm`, `d3dx_hlsl_to_msl.cpp` | ~8,000 LOC |
| [`runtime/win32/`](../runtime/win32/) | Win32 HLE (`kernel32`, `user32`/`gdi32`, `advapi32`/`shell32`/COM, `winmm`/`ws2_32`, VFS) | `kernel32.cpp`, `user32_gdi.cpp`, `winmm_net.cpp`, `advapi_shell_com.cpp`, `vfs.cpp` | ~4,800 LOC |
| [`runtime/audio/`](../runtime/audio/) | DirectSound8 COM implementation backed by Apple CoreAudio | `dsound_coreaudio.mm` | ~630 LOC |
| [`runtime/input/`](../runtime/input/) | DirectInput8, XInput & Force Feedback backed by SDL3 | `input_sdl.cpp` | ~1,070 LOC |
| [`runtime/video/`](../runtime/video/) | DirectShow webcam capture graph backed by Apple AVFoundation | `webcam_avfoundation.mm` | ~1,300 LOC |
| [`runtime/launcher/`](../runtime/launcher/) | Entry point, crash handler, game-dir discovery & Cocoa folder picker | `main.cpp`, `macos_dialogs.mm` | ~290 LOC |
| [`tools/`](../tools/) & [`install.sh`](../install.sh) | One-command installer, standalone `.app` packager, Metal shader verifier & analysis tools | `install.sh`, `package_app.sh`, `verify_shaders.mm` | ~1,900 LOC |

---

## 1. Static Recompiler Architecture (`recompiler/`)

### 1.1 PE32 Loader ([pe_image.cpp](../recompiler/src/pe_image.cpp))
Parses `BurnoutParadise.exe` (PE32 header, section table, `.text` boundaries, Import Address Table across all DLLs, exports, and `.rsrc` resource directory) and maps virtual addresses directly into a contiguous read buffer for Capstone disassembly.

### 1.2 Control-Flow Graph & Switch-Table Analyzer ([cfg_analyzer.cpp](../recompiler/src/cfg_analyzer.cpp))
Performs recursive-descent disassembly starting from `WinMainCRTStartup`, RTTI vtables, callback pointers, and function prologues:
- Resolves indirect `jmp [base + reg*4]` switch jump tables cleanly into native C `switch (...)` statements.
- Reaches **>99.5% `.text` instruction coverage** across ~25,700+ functions and ~1.96M x86 instructions.
- Emits fallback `bp_jmp_indirect()` / `bp_call_indirect()` transitions for any dynamically computed target so execution never traps.

### 1.3 Complete x86 / x87 / MMX / SSE1–2 Lifter ([lifter.cpp](../recompiler/src/lifter.cpp), [lifter_fpu.cpp](../recompiler/src/lifter_fpu.cpp), [lifter_simd.cpp](../recompiler/src/lifter_simd.cpp))
Translates every reachable x86 instruction into explicit, endian-safe, unaligned-safe C11 operating on `X86Context* ctx`:
- **Integer & Flag Semantics**: Exact `CF`, `PF`, `AF`, `ZF`, `SF`, `OF`, `DF` calculation via inline ALU helpers (`alu_add*`, `alu_sub*`, `flags_logic*`, bit-test `BT`/`BTS`/`BTR`/`BTC` including memory-indexed bit offsets, atomic `LOCK XADD`/`LOCK CMPXCHG`/`LOCK CMPXCHG8B` via `__atomic_*`).
- **x87 FPU**: Full 8-register stack (`st[0..7]`, `fpu_top`, `fpu_sw`, `fpu_cw`), 80-bit extended-precision `FLD`/`FSTP` memory conversion, `FPREM`/`FPREM1` with C2 flag semantics, `FNSTSW AX`, and exact rounding control.
- **MMX & SSE / SSE2**: Complete 64-bit `MmxReg` and 128-bit `XmmReg` scalar/packed floating-point and integer arithmetic, shuffles, unpacks, comparisons, and ARM64-safe `CVTTPS2PI`/`CVTTSS2SI` clamping (handling NaN/overflow identically to x86 `0x80000000` instead of ARM64 saturation).
- **Zero unhandled mnemonics** across all 1.96M instructions of `BurnoutParadise.exe`.

### 1.4 Chunked C Emitter & Native Hot-Path Overrides ([emitter.cpp](../recompiler/src/emitter.cpp))
Emits 128 balanced C translation units (`recomp_000.c` – `recomp_127.c`) so Clang compiles across all Apple Silicon CPU cores in parallel, plus `func_table.c` and `iat_table.c`.

To eliminate known emulation bottlenecks discovered via live 500 Hz Mach PC profiling, the emitter automatically substitutes bit-exact native Apple Silicon implementations for four hot leaf routines:
- `func_009AB390` (`memset`) → native hardware `::memset`
- `func_009AB760` (`memcpy`/`memmove`) → native hardware `::memmove`
- `func_008C2D90` (`RWAudioCore` float scale `dst[i] = src[i] * gain`) → restrict-dispatched NEON-auto-vectorizable C
- `func_008CBB80` (`RWAudioCore` float mix-add `dst[i] += src[i] * gain`) → restrict-dispatched NEON-auto-vectorizable C

### 1.5 Relocated AEMS Audio DSP Recompiler ([aems_recomp.cpp](../recompiler/src/aems_recomp.cpp))
Burnout Paradise's engine and boost sound banks (`SOUND/AEMS/*.BUNDLE`) embed 24 tiny **dynamically relocated x86 machine-code DSP routines** inside zlib-compressed `bnd2` archives that Windows normally executes from heap memory. Because Apple Silicon cannot execute x86 heap code:
- `bp_recomp_aems` extracts all 24 DSP modules at build time (case-insensitively across `SOUND/AEMS`), resolves their `E8` call relocations against the host AEMS function table at `0x00B15598`, lifts them with the same x86 lifter into `generated/recomp_aems.c` (compiled at `-O3`), and generates a signature-matched lookup table (`bp_lookup_aems_func`).
- At runtime, when the game calls `VirtualProtect(..., PAGE_EXECUTE_*)` or jumps into a relocated AEMS buffer, `dispatch.cpp` matches the module fingerprint and binds the compiled ARM64 function into a **lock-free 256-entry atomic dispatch cache**.

---

## 2. Guest Memory Map & Dispatch (`runtime/cpu/`)

### Flat 4 GiB Virtual Address Space ([memory.h](../runtime/cpu/memory.h), [memory.cpp](../runtime/cpu/memory.cpp))
On startup, `GuestMemory::init()` reserves a single contiguous **4 GiB** `mmap` address window (`g_mem`), giving every 32-bit guest pointer `va` direct `O(1)` host addressing (`g_mem + va`) with zero software MMU page-table lookups:

| Guest VA Range | Region | Purpose |
|---|---|---|
| `0x00010000 – 0x003FFFFF` | Low Scratch / PEB | Command line, environment strings, low-address allocations |
| `0x00400000 – 0x012C3000` | PE32 Image | Original `BurnoutParadise.exe` sections (`.text`, `.rdata`, `.data`, `.rsrc`) |
| `0x01400000 – 0x017FFFFF` | Synthetic COM Arena | Bump-allocated COM objects and vtable pointer arrays |
| `0x01800000 – 0x01FFFFFF` | Per-Thread TEBs | 8 KiB Thread Environment Blocks (up to 1,024 threads; `fs:[0]` SEH, TLS) |
| `0x02000000 – 0x0FFFFFFF` | Thread Stacks | 4 MiB guest stacks per thread (recycled on thread exit) |
| `0x10000000 – 0x7FE00000` | Guest Heap / VirtualAlloc | ~1.75 GiB `VirtualAlloc` + `HeapAlloc` arena |
| `0xFC000000 – 0xFCFFFFFF` | Dynamic Thunks | Synthetic addresses returned by `GetProcAddress` |
| `0xFD000000 – 0xFDFFFFFF` | COM Method Thunks | Synthetic vtable entries for D3D9, DSound, DInput, DirectShow, WMI |
| `0xFE000000 – 0xFEFFFFFF` | IAT Import Thunks | Written directly into `BurnoutParadise.exe`'s IAT slots at boot |

### `O(1)` Dispatch Engine ([dispatch.cpp](../runtime/cpu/dispatch.cpp))
- **Direct calls**: Intra-binary calls compile directly into C function calls (`func_XXXXXXXX(ctx)`).
- **Indirect calls (`bp_call_indirect` / `bp_jmp_indirect`)**:
  1. `.text` VAs index directly into a flat pointer array `g_text_table[va - g_text_base]` (`O(1)`, zero hashing, zero locking).
  2. Thunk VAs (`0xFE...`, `0xFD...`, `0xFC...`) index directly into `g_iat_thunks`, `g_com_thunks`, or `g_dyn_thunks`.
  3. Relocated AEMS DSP VAs hit the lock-free 256-entry atomic cache `g_dyn_cache_fast[]`.

---

## 3. Win32 HLE, Concurrency & Subsystems (`runtime/`)

### Win32 API & Case-Insensitive VFS (`runtime/win32/`)
Over **390 Win32 functions** and **37+ COM vtables** are implemented natively:
- **[kernel32.cpp](../runtime/win32/kernel32.cpp)** (~176 APIs): Memory (`VirtualAlloc`/`HeapAlloc`), file I/O (including `OVERLAPPED` async reads/writes and `FindFirstFile`/`FindNextFile`), threads (`CreateThread`, TLS, `SetThreadPriority`), synchronization (`CriticalSection`, `Event`, `Mutex`, `Semaphore`, `WaitForSingleObject`, `WaitForMultipleObjects`), INI files, PE `.rsrc` loading, locale/codepage conversion, and `QueryPerformanceCounter`.
- **[user32_gdi.cpp](../runtime/win32/user32_gdi.cpp)** (~81 APIs): SDL3 window lifecycle, Win32 message queue (`PeekMessageA`, `DispatchMessageA`, `WM_ACTIVATEAPP`, `WM_CHAR`, mouse/cursor capture), dynamic macOS Retina display mode enumeration (`EnumDisplaySettingsA`), and in-game hotkeys.
- **[advapi_shell_com.cpp](../runtime/win32/advapi_shell_com.cpp)** (~65 APIs + WMI COM): Registry virtualization, `SHGetFolderPathA` → macOS Application Support, `CoCreateInstance`, WMI `IWbemLocator`/`IWbemServices` (needed to activate Burnout's XInput controller path!), `RPCRT4` UUIDs, and `NETAPI32` MAC address queries via `getifaddrs` (`AF_LINK`).
- **[winmm_net.cpp](../runtime/win32/winmm_net.cpp)** (~64 APIs): Multimedia timers (`timeGetTime`, `timeBeginPeriod`), `waveIn`/`waveOut`, and full POSIX-backed Winsock2 (`socket`, non-blocking `connect`, `select` with failed-connect `efds` semantics, `WSARecv`/`WSARecvFrom` overlapped I/O, `WSAWaitForMultipleEvents`, thread-safe `getaddrinfo`, and optional community revival server routing via `/etc/hosts` or `BP_ALLOW_EA_DNS=1`).
- **[vfs.cpp](../runtime/win32/vfs.cpp)**: Translates Windows backslash paths, drive letters (`C:\...`), and mixed-case filenames into macOS POSIX paths, routing read-only assets to `game/` and writable saves/configs/shader caches to `~/Library/Application Support/BurnoutParadise/`.

### Synchronization & Frame-Pacing Engineering
- **Zero-Contention Per-Handle Sync**: Every `WinHandle` owns a dedicated `std::mutex` and `std::condition_variable` (`win32_common.h`), eliminating global mutex contention and broadcast thundering herds across Burnout's ~20 active threads. Multi-object waits (`WaitForMultipleObjects`) acquire unique handle mutexes in strict ascending pointer order (provably deadlock-free).
- **Criterion Thread-Name Capture**: `RaiseException(0x406D1388)` (`THREADNAME_INFO`) captures Criterion's exact engine thread names (`RWAudioCore Dac`, `DispatchThread`, `Job Manager - Job Thread`, `CgsFileSystem:p_hdd`, etc.) and binds them to macOS `pthread_setname_np` and the live Mach profiler.
- **Two-Stage 60.00 Hz Frame Pacer**: Criterion's PC frame limiter (`func_0083A370`) normally busy-waits on `QueryPerformanceCounter()` at 100% CPU whenever monitor refresh rate ≠ 60 Hz (such as 120 Hz ProMotion or windowed mode). BPRecomp promotes caller `0x0083A3B7` inside `QueryPerformanceCounter` to `QOS_CLASS_USER_INTERACTIVE` and sleeps via Apple's kernel real-time deadline primitive **`mach_wait_until()`** in a coarse pass (`1.5 ms` margin) plus adaptive halving slices down to `0.20 ms` before the exact 60 Hz target, letting the original loop micro-spin (with ARM64 `yield`) for the final `0.20 ms` — delivering microsecond-exact 60.00 Hz pacing while sleeping at 0% CPU for >75% of every frame.
- **Job Manager Idle Efficiency & Adaptive `Sleep(0)`**: Raises `JobThread::Run()`'s (`0x0094B3A3`) 1 ms safety-net timeout to 10 ms while preserving instant `<5 µs` wakeups via `SetEvent`, and backs off sustained `Sleep(0)` spin loops after 4 instant `sched_yield()`s to `50 µs`.

### Audio, Input & Webcam Bridges
- **CoreAudio DirectSound8 ([dsound_coreaudio.mm](../runtime/audio/dsound_coreaudio.mm))**: Implements `IDirectSound8` and `IDirectSoundBuffer8` (Lock/Unlock ring buffers, Play/Stop/SetVolume/SetPan/SetFrequency/GetCurrentPosition) feeding a 48 kHz real-time CoreAudio `AUGraph`/`AudioUnit` render callback, with deferred guest ring-buffer reclamation in `~DSoundBufferObj()` to prevent use-after-free races on concurrent release.
- **SDL3 Input ([input_sdl.cpp](../runtime/input/input_sdl.cpp))**: Implements `IDirectInput8A`, `IDirectInputDevice8A` (keyboard, mouse, joysticks/wheels, `GetObjectInfo`, `GetProperty`, DirectInput key names & icon scan codes, Force Feedback `IDirectInputEffect`), and `XInputGetState`/`XInputSetState` with throttled device hotplug enumeration.
- **AVFoundation Webcam ([webcam_avfoundation.mm](../runtime/video/webcam_avfoundation.mm))**: Implements 31 DirectShow COM methods (`ICreateDevEnum`, `IEnumMoniker`, `IMoniker`, `IGraphBuilder`, `ICaptureGraphBuilder2`, `IBaseFilter`, `ISampleGrabber`, `IMediaControl`, etc.) bridging live macOS cameras (FaceTime HD, Continuity Camera, USB webcams) straight into Burnout's Driver's License photo and Mugshot capture system.

---

## Related Documentation

- **[Graphics & Metal Shader Pipeline](GRAPHICS.md)** — Deep dive into the D3D9 → Metal renderer and HLSL SM3.0 → MSL transpiler.
- **[Diagnostics, Verification & Performance](DIAGNOSTICS_AND_PERFORMANCE.md)** — Live Frame Inspector, 500 Hz Mach Profiler, `verify_shaders`, and environment variables.
- **[Installation & Troubleshooting](INSTALLATION.md)** — Complete setup, packaging, and troubleshooting guide.
