# AMD Polaris / GCN (Radeon RX 580) Adaptation Notes

This fork adapts [JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch](https://github.com/JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch) (`v0.3.1-beta`) to run **FINAL FANTASY VII REBIRTH** on **AMD Polaris / GCN** GPUs such as the **Radeon RX 580** (and similar Feature Level `12_0` + Wave64-only GPUs).

## Why upstream v0.3.1-beta does not run on RX 580

Upstream `v0.3.1-beta` targets GPUs like NVIDIA Volta and Pascal, which expose **DirectX 12 Feature Level `12_1`** and execute **32-lane waves**. On an AMD Radeon RX 580 (Polaris / GCN 4, driver `31.0.21927.6001`), the hardware reports:

```text
GPU: shader model 67, native 16-bit ops 0, raytracing tier 0, VRS tier 0, binding tier 3, CR tier 0, ROV 0, wave 64-64
```

This creates **three** incompatibilities (the first is already handled by upstream `v0.2.0+`, and the other two are solved by this fork):

1. **No native 16-bit shader math (`Native16BitShaderOps = 0`):** already handled by upstream `meshemu-conv --lower16` (`precache\lower16\` and `cache\lower16\`).
2. **Feature Level capped at `12_0` (no `12_1` or `12_2`):** `D3D12CreateDevice` fails with `DXGI_ERROR_UNSUPPORTED` (`0x887a0004`) for both `12_2` (`0xC200`) and `12_1` (`0xC100`), and the game also queries `CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS)` expecting `12_2` and `12_1`.
3. **Fixed Wave64 execution (`wave 64-64`):** several Shader Model 6.6 shaders in the game declare `[WaveSize(32)]` in DXIL metadata (`i32 11, !<N>` → `!<N> = !{i32 32}`). The AMD Polaris driver rejects PSO creation for those shaders because the hardware only supports Wave64.

---

## Summary of Code Changes

### 1. Feature Level `12_0` fallback & `12_1` spoofing (`proxy/proxy.cpp`)

- **`Proxy_D3D12CreateDevice`**: when the game requests `D3D_FEATURE_LEVEL_12_2` or `D3D_FEATURE_LEVEL_12_1` and creation fails, the proxy now steps down `12_2 -> 12_1 -> 12_0` (or `12_1 -> 12_0`). If `12_0` succeeds, capability spoofing is enabled (`g_spoof122 = true`).
- **`Hk_CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS)`**: in addition to spoofing `12_2` (`0xC200`) when requested, the hook now also reports `12_1` (`0xC100`) when the game queries `{12_1, 12_0}`, returning `S_OK` with the highest requested level (`12_2` or `12_1`).
- **`HookDevice` diagnostics**: also queries `D3D12_FEATURE_D3D12_OPTIONS` and `D3D12_FEATURE_D3D12_OPTIONS1` once at startup and logs `binding tier`, `CR tier`, `ROV`, and `wave <min>-<max>` to `meshemu.log`.

### 2. Automatic WaveSize(32) → WaveSize(64) repair (`converter/wavefix.cpp` & `proxy/proxy.cpp`)

- **`converter/wavefix.cpp` (`meshemu\tools\wavefix.exe`)**: standalone C++17 utility using the bundled `dxcompiler.dll` (`IDxcUtils`, `IDxcCompiler3`, `IDxcAssembler`, `IDxcValidator` — no `dxil.dll` needed):
  - **CLI:**
    - `wavefix scan <in.dxil>` — inspects declared wave size and reports whether rewriting is safe.
    - `wavefix fix <in.dxil> <out.dxil>` — rewrites the declared wave size to match the active GPU's `WaveLaneCountMin` (queried via `D3D12_FEATURE_D3D12_OPTIONS1`, defaulting to `64`), reassembles and re-validates/signs the DXIL container.
  - **Safety guard:** inspects the disassembled DXIL LLVM IR for 34 wave-, quad-, and derivative-sensitive intrinsics (`waveGetLane*`, `waveActive*`, `waveAll`, `waveAny`, `waveReadLane*`, `wavePrefix`, `waveIsFirstLane`, `waveMatch`, `waveMultiPrefix`, `QuadRead*`, `quad*`, `Derivatives`, `derivFine`, `derivCoarse`, `ddx`, `ddy`, `fwidth`). If any is present, `wavefix` refuses with exit code `3` instead of silently breaking shader math.
- **Proxy integration (`proxy/proxy.cpp`)**:
  - Factored external process execution into `RunTool(cmd, priority, timeoutMs)` with timeout protection (`TerminateProcess` on `WAIT_TIMEOUT`, 30 seconds for `wavefix.exe`).
  - Added `RepairWave64` (caching repaired shaders in `meshemu\cache\wave64\<id>.dxil` and dumping originals in `meshemu\dump\wave64\<id>.dxil`) and `RepairStreamWave64`.
  - In `Hk_CreateComputePipelineState` and `Hk_CreatePipelineState` (non-mesh pipelines), if pipeline creation still fails after `lower16`, the proxy invokes `wavefix.exe` and retries PSO creation with the wave-size-repaired shader(s).

### 3. Build & Packaging (`converter/build.cmd`, `build.ps1`, `VERSION`)

- `converter/build.cmd` compiles `wavefix.cpp` alongside `dxasm.cpp` (linking `d3d12.lib`).
- `build.ps1` bundles `wavefix.exe` into `End\Binaries\Win64\meshemu\tools\` inside the drag-and-drop release zip (`dist\FF7R-Mesh-Shaderless-patch-<version>.zip`).

---

## Verified Test Results (AMD Radeon RX 580)

Tested on **AMD Radeon RX 580** (Windows, driver `31.0.21927.6001`):

- Device creation succeeds via `12_2 -> 12_1 -> 12_0` fallback (`0x00000000`).
- Precache converts all **2,639** VS-mode mesh shaders + **4** 16-bit lowered shaders from the game pak (`701` per-pair on demand).
- **10** Wave32-declared game shaders encountered during gameplay are automatically identified as safe, rewritten from `!{i32 32}` to `!{i32 64}`, re-signed, cached in `meshemu\cache\wave64\`, and accepted by the AMD driver (`-> 00000000`).
- Over **9.6 million** `ExecuteIndirect(DispatchMesh)` draws emulated in a single play session with `skipped: 0`.
- Rebuilt `wavefix.exe` from this source tree verified **10/10 byte-for-byte identical** against all 10 cached shaders from gameplay.

### Recommended Settings for RX 580 (4 GB / 8 GB)

- **Resolution:** `1280×720` (or `1080p` with dynamic/scaled resolution).
- **Shadows:** Low (`sg.ShadowQuality=0`).
- **Textures / Skeletal Mesh:** Low–Medium (`sg.TextureQuality=1`, `sg.SkeletalMeshQuality=1`), especially on 4 GB cards since the emulation scratch buffer uses ~256 MB of VRAM.
- **VSync / Frame limit:** disabled or capped to 30/60 FPS depending on preference.
