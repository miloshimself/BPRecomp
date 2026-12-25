# Graphics Engine — Direct3D 9 → Apple Metal & HLSL → MSL Pipeline

Burnout Paradise's PC renderer is built around Direct3D 9 and Shader Model 3.0 HLSL shaders (with multi-pass cascaded shadows, Z-prepass, reflections, bloom, procedural sky/stars, and 3D color grading). BPRecomp implements a native **Apple Metal** D3D9 backend ([d3d9_metal.mm](../runtime/d3d9/d3d9_metal.mm)) paired with a dedicated **HLSL SM3.0 → Metal Shading Language (MSL)** transpiler ([d3dx_hlsl_to_msl.cpp](../runtime/d3d9/d3dx_hlsl_to_msl.cpp)).

---

## Rendering & Shader Pipeline

```mermaid
flowchart LR
    subgraph Guest["Statically Recompiled Game"]
        D3D["IDirect3DDevice9 Calls<br/>(~3,000–5,000 draws/frame)"]
        HLSL["HLSL SM3.0 Sources<br/>(SHADERS.BNDL + BurnoutParadise.exe)"]
    end

    subgraph Transpiler["HLSL → MSL Compiler (d3dx_hlsl_to_msl.cpp)"]
        PP["Preprocessor<br/>(#define, #ifdef, ## paste)"]
        PARSE["Tokenizer & AST Parser<br/>(Sem / Const / Sampler Reflection)"]
        EMIT["MSL Codegen<br/>(D3D9 coords, bias(), [[point_size]],<br/>bilinear gather PCF)"]
        CACHE["Disk Cache (BPH6)<br/>~/Library/Application Support/BurnoutParadise/"]
        PP --> PARSE --> EMIT --> CACHE
    end

    subgraph Metal["Apple Metal Renderer (d3d9_metal.mm)"]
        SHADOW["Per-Pass State Shadowing<br/>(~95% PSO skips, ~99% DS skips)"]
        CONST["Dirty-Tracked 16B Ring Buffers<br/>(max_const_reg trimmed uploads)"]
        PASS["Metal Render Passes<br/>3-Cascade Shadows → Cubemap → Z-Prepass →<br/>Main Scene (sRGB Views) → Bloom → 3D LUT"]
        PRESENT["Retina CAMetalLayer Present"]
        SHADOW --> PASS
        CONST --> PASS
        PASS --> PRESENT
    end

    HLSL --> PP
    D3D --> SHADOW
    D3D --> CONST
    CACHE --> PASS
```

---

## 1. HLSL Shader Model 3.0 → MSL Transpiler ([d3dx_hlsl_to_msl.cpp](../runtime/d3d9/d3dx_hlsl_to_msl.cpp))

Burnout Paradise compiles its HLSL shaders at runtime via `D3DXCompileShader` / `D3DXAssembleShader`. Rather than translating opaque DXBC bytecode, BPRecomp intercepts the HLSL source and macros directly inside `D3DXCompileShader` and transpiles directly to clean, idiomatic Metal Shading Language:

### Key Transpiler Capabilities
- **Full C/HLSL Preprocessor**: Evaluates `#define` object/function macros, `#if`/`#ifdef`/`#elif`/`#else`, and C/HLSL **`##` token pasting** (critical for Burnout's macro-generated vertex UV and lighting permutations).
- **Exact Constant Register Reflection (`ID3DXConstantTable`)**: Parses `register(cN)`, `register(sN)`, structs, arrays, and matrix packing (row-major vs column-major) to build a binary-compatible `ID3DXConstantTable` queried by the game, while recording each shader's tightest `max_const_reg` bound for minimal GPU uploads.
- **D3D9 → Metal Semantic & Coordinate Parity**:
  - Maps D3D9 `POSITION`, `NORMAL`, `TEXCOORD0..7`, `COLOR0..1`, `TANGENT`, `BINORMAL`, `BLENDWEIGHT`, `BLENDINDICES`, `VPOS`, and `VFACE` to Metal stage-in / stage-out attributes with exact VS→PS type matching.
  - Emits `[[point_size]]` fed by `BpVsState` (`D3DRS_POINTSIZE`, guarding vendor alpha-to-coverage FourCCs `'A2M0'`/`'A2M1'`/`'ATOC'`) so `D3DPT_POINTLIST` passes (such as Paradise City's ~4,000-star dusk/night sky) render with exact pixel sizing on Metal.
  - Translates `D3DSAMP_MIPMAPLODBIAS` (`ss[stage][8]`) via `BpPsState::lod_bias[4]` into Metal `bias(...)` texture sampling in fragment shaders (`level(0.0f)` in vertex shaders).
  - Implements hardware-accurate **bilinear gather PCF** for Burnout's 3-cascade shadow maps.
- **Precision & Invariance Strategy**:
  - **Vertex Shaders**: Compiled with `preserveInvariance = YES` and `MTLMathModeSafe` so Z-prepass and color-pass clip positions are bit-identical (zero Z-fighting on overlapping world geometry).
  - **Pixel Shaders**: Compiled with `MTLMathModeFast` to unlock Apple GPU FMA fusion and fast transcendental ALU throughput with lower thermal draw.
- **Persistent Disk Cache (`BPH6`)**: Transpiled MSL and reflection tables are cached on disk (`ShaderCache.bph6`). Cache magic auto-migrates whenever the transpiler format changes, eliminating runtime shader stutter on subsequent launches.

---

## 2. Direct3D 9 → Apple Metal Backend ([d3d9_metal.mm](../runtime/d3d9/d3d9_metal.mm))

### Render State & Texture Parity
An exhaustive audit across all 128 recompiled game chunks verified coverage of all **44 active D3D9 render states** and all **10 sampler states (`1..10`)**:

| D3D9 Feature | Apple Metal Implementation |
|---|---|
| **`D3DRS_SRGBWRITEENABLE`** | Cached `MTLPixelFormatBGRA8Unorm_sRGB` / `RGBA8Unorm_sRGB` texture views (`MTLTextureUsagePixelFormatView`) with D3D9-exact raw `Clear()` handling |
| **3-Cascade Shadows** | Dedicated depth render targets with exact per-cascade `Clear()`, depth bias (`D3DRS_DEPTHBIAS` / `SLOPESCALEDEPTHBIAS`), and bilinear gather PCF |
| **Multiple Render Targets (MRT)** | Full MRT pipeline state keying including `R32F` / `RGBA16F` formats and blend-state compatibility |
| **2D, Cube & 3D Volume Textures** | Unified `apply_d3d_swizzle()` across 2D, Cube (6-face environment reflections), and Volume (3D color grading LUT) textures, including `D3DFMT_L16` → `(R, R, R, 1)` and `D3DFMT_DXT1/3/5` (BC1/BC2/BC3) |
| **Mip Filtering & `MAXMIPLEVEL`** | Exact `MTLSamplerMipFilter` mapping including `D3DSAMP_MIPFILTER=NONE` with non-zero `MAXMIPLEVEL` |
| **Dynamic Vertex & Index Buffers** | Ring-buffered `MTLBuffer` allocation avoiding CPU/GPU write hazards across overlapping in-flight frames |
| **Retina & HiDPI Presentation** | Dynamic macOS backing-pixel mode enumeration via `NSScreen` + `CAMetalLayer` presentation with `SetGammaRamp` support |

### Draw-Loop & GPU Bandwidth Optimizations
Paradise City scenes routinely submit **3,000–5,000 draw calls per frame**. To keep Metal encoding around **`0.4–0.6 ms/frame`** on Apple Silicon:
1. **Zero-Lookup Draw Loop**: `SetVertexShader`, `SetPixelShader`, `SetVertexDeclaration`, `SetIndices`, `SetStreamSource`, and `SetTexture` cache direct `std::shared_ptr` pointers (cleared safely on `Release()`), eliminating ~10,000 `unordered_map::find` lookups per frame inside `prepare_draw()`.
2. **Per-Pass Metal State Shadowing**: Tracks encoder-local shadows (`enc_pso`, `enc_ds`, `enc_stencil_ref`, `enc_blend_factor`, `enc_bias`, `enc_fill_mode`, `enc_cull_mode`, `enc_scissor`, `enc_point_size`, `enc_ps_state`, `enc_ps_tex[16]`, `enc_ps_smp[16]`, `enc_vb[4]`) alongside dirty flags (`pso_dirty`, `ds_dirty`, `ps_state_dirty`, `smp_dirty_mask`). In live 3D captures, this skips **~95% of PSO binds** and **~99% of DepthStencil binds**.
3. **Trimmed & Dirty-Tracked Constant Uploads**: Uses each shader's reflected `max_const_reg` and byte-diff dirty tracking on `SetVertexShaderConstantF` / `SetPixelShaderConstantF` with 16-byte ring alignment — cutting constant-buffer traffic by **~94%** (from ~38 MB/frame down to ~1.5–2.3 MB/frame).

---

## 3. Automated Metal Shader Verification ([tools/verify_shaders.mm](../tools/verify_shaders.mm))

BPRecomp ships a permanent, automated verification tool (`verify_shaders`) that extracts every shader from `game/SHADERS.BNDL` and `game/BurnoutParadise.exe`, transpiles all permutations to MSL, validates semantic invariants (no leftover `##` tokens, valid register bounds, exact VS→PS varying compatibility), and compiles every single shader through Apple's live Metal GPU compiler:

```bash
cmake --build build --target verify_shaders -j$(sysctl -n hw.ncpu)
./build/verify_shaders game
```

### Verified Baseline (Apple M4 Pro, Metal)
- **1,000 / 1,000** shader permutations transpiled & compiled on Apple Metal with **0 errors** (~17 seconds total).
- **436 / 436** Vertex Shader → Pixel Shader varying interface pairs verified with **0 mismatches**.

For live in-game render-pass inspection (`Cmd+Shift+D`), see **[Diagnostics, Verification & Performance](DIAGNOSTICS_AND_PERFORMANCE.md)**.
