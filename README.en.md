# FF7:Rebirth Mesh-Shaderless patch (AMD RX 580 / Polaris Fork)
# Initially made by JamieTheAnything with assistance with Claude, any further commits/merges/Forks should be made and authored by people.

> **Language:** English | [Português (Brasil) — README.md](README.md)  
> **Fork notes:** This fork extends [JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch](https://github.com/JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch) (`v0.3.1-beta`) with **DirectX 12 Feature Level `12_0`** support and automatic **`WaveSize(32)` → `WaveSize(64)`** shader repair (`wavefix.exe`) for **AMD Polaris / GCN** GPUs such as the **Radeon RX 580**. See [docs/POLARIS_RX580.md](docs/POLARIS_RX580.md) for full technical details.

Play **FINAL FANTASY VII REBIRTH** (PC) on a DirectX 12 GPU **without mesh shader support**.

The PC version requires DirectX 12 Ultimate because it draws its geometry with mesh shaders, and refuses to
start on older GPUs. This patch is a drop-in `d3d12.dll` that sits next to the game. It reports mesh shader
support to the game and translates every mesh shader draw into compute and vertex shader work that older GPUs
can run. The game's files are not modified.

> **Status: v0.3.1-beta-rx580.3.** Upstream tested on NVIDIA TITAN V (Volta) and NVIDIA Quadro P1000 (Pascal).
> This fork has been tested on an **AMD Radeon RX 580 (Polaris / GCN, Feature Level `12_0`, fixed Wave64, no native 16-bit shader math)**.
> Other Polaris / GCN GPUs (RX 470/480/570/590) and Feature Level `12_0`/`12_1` cards meeting the requirements below should also work.

## Requirements

- Linux is also supported as well however distro-distro compatibility may vary, double check the issues/community to make sure.
- Windows 11, or Windows 10 version 22H2, 64-bit, and the Steam or Epic PC version of FINAL FANTASY VII
  REBIRTH. Older Windows 10 releases (1909 and earlier) have a D3D12 runtime that predates DX12 Ultimate and
  fail at startup with `CreateCommandSignature ... E_INVALIDARG`.
- A DirectX 12 GPU with **feature level 12_0 or higher** (`12_0` supported in this fork; upstream required `12_1`), **Shader Model 6.6** and **resource binding tier 3**, with a
  current driver. The patch fills in mesh shaders, native 16-bit typed loads, and safe `WaveSize(32)` → `WaveSize(64)` metadata repair: if the game needs another feature your GPU lacks, it
  will still not run.
- About **300 MB of VRAM** on top of what the game uses (the patch's working buffer). A 4 GB card runs the
  game at the lowest settings, with little memory to spare.

## Install

1. Download `FF7R-Mesh-Shaderless-patch-0.3.1-beta-rx580.3.zip` from [Releases](../../releases) and close the game.
2. Open the game folder. In Steam: right-click FINAL FANTASY VII REBIRTH → **Manage** → **Browse local
   files**. It is the folder that has `End`, `Engine` and `ff7rebirth.exe`.
3. Open the zip and drag its **`End`** folder into the game folder. Let Windows merge the folders and
   replace the files when it asks.
4. Start the game normally.

That puts `d3d12.dll` and a `meshemu` folder (`meshemu-conv.exe`, `wavefix.exe`, `dxcompiler.dll`,
and docs) in `End\Binaries\Win64`. Nothing else is needed: no Python, no download, no script.

## Uninstall

Close the game and delete `End\Binaries\Win64\d3d12.dll` and the `End\Binaries\Win64\meshemu` folder.

## How it works

- **Capability spoofing:** when the GPU refuses feature level `12_2` (or `12_1` on Feature Level `12_0` GPUs such as AMD Polaris / RX 580), the device falls back `12_2 -> 12_1 -> 12_0`, and the game is told `12_2` / `12_1` and mesh shader tier 1 are available.
- **Wave-size precache & proactive RAM cache for fixed-Wave64 GPUs** (`conv/` + `converter/wavefix.cpp` + `proxy/proxy.cpp`): all **64** SM 6.6 game shaders in `pakchunk0-WindowsNoEditor.pak` that declare `[WaveSize(32)]` are verified free of 34 wave/quad/derivative intrinsics, rewritten to `WaveSize(64)` ahead of time during `meshemu-conv.exe precache --wave64` (`precache\wave64\`), preloaded into RAM at startup, and swapped proactively across PSO creation and `ID3D12PipelineLibrary` loads — eliminating 12-second on-demand shader-repair stalls during cutscenes.
- **D3D12 runtime performance & stability hardening:** persistent internal `ID3D12PipelineLibrary1` (`meshemu\pso_cache.bin`, ~590x faster warm PSO loads), in-session compute PSO deduplication, lock-free & zero-heap-allocation command-list hot path with lazy graphics/compute state retention, single-Wave64 `NumThreads=(64,1,1)` index compute shaders for all 296 `(128, 64)` open-world meshlet shaders, fast bit-shift/mask group unpacking avoiding 32-bit `udiv`/`urem` on GCN, DXIL dead-code elimination (DCE), plus `Close -> COMMON` scratch barriers and skip-token PSOs (adapted from `FF7RebirthLegacyGPUCompat`, MIT).
- **Shader conversion, 16-bit lowering & draw translation:** inherited from upstream `v0.3.1-beta` (`conv/meshemu-conv.exe` + `proxy/proxy.cpp`). See [docs/DESIGN.md](docs/DESIGN.md).

## Building from source

Needs Visual Studio 2022 or newer with "Desktop development with C++", Rust (`cargo`), and Python 3.8+.

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```

## License

[GNU General Public License v3.0](LICENSE), with an additional permission (GPLv3 section 7) for combining
the patch with Microsoft's DirectX Shader Compiler. Details: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
