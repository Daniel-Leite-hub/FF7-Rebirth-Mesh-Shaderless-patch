# Changelog

## v0.3.1-beta-rx580.3 (2026-12-23): redução de oscilação de frametime (`ms`), `pso_cache.bin`, hot path lock-free e shaders otimizados para GCN/Wave64

- **Cache persistente de PSOs nativos em disco (`ID3D12PipelineLibrary1` → `meshemu\pso_cache.bin`) e deduplicação de CS (`proxy/proxy.cpp`):**
  - Mantém uma `ID3D12PipelineLibrary1` interna persistida atomicamente em `meshemu\pso_cache.bin` (com chaves de 128 bits independentes de ponteiros ASLR, serializando bytes das root signatures), eliminando os picos de compilação fria de `50–518 ms` do driver AMD ao recriar PSOs de mesh (`51,0 ms -> 0,086 ms` medido na RX 580).
  - Deduplica `ID3D12PipelineState*` de compute por `(computeRs, ms)` na sessão (`g_csPsoDedup`) e mantém blobs de `precache\` em RAM sob demanda (`g_precacheBlobs`), evitando recompilar o mesmo compute shader para dezenas de materiais e reduzindo *misses* no cache de instruções L1 (`SQC` de 32 KB) da Polaris.
- **Hot path *lock-free*, zero alocações na heap e retenção *lazy* de estado gráfico/compute (`proxy/proxy.cpp`):**
  - Eliminados todos os 3 locks globais do caminho quente de gravação (`EmuInit` atômico, tabela `g_fastMeshSigs` *lock-free* em `Hk_ClExecuteIndirect` e cache MRU `thread_local` + `ClState::emu` em `SetPipelineState`), removendo contenção entre threads paralelas de RHI (especialmente em CPUs dual-CCX como Ryzen Zen 1).
  - `BindState` / `RootArg` agora usam armazenamento fixo inline (64 DWORDs, zero `malloc`/`free` em `Reset` / `Set*RootSignature`).
  - Nunca faz bind do PSO dummy `kNullVs` no hardware e mantém `TRIANGLELIST`, `IndexBufferView`, `emuSrv`, `emuUav` e `emuOff` retidos entre draws de mesh consecutivos em listas `DIRECT`, restaurando o estado gráfico original apenas antes de draws não-mesh, bundles, meta-commands ou `Close()` (>55% menos chamadas ao driver por mesh draw).
- **Otimizações de código DXIL para AMD Polaris / GCN4 (`conv/src/ir.rs` → `meshemu-conv.exe v0.1.2`):**
  - **Corte de 50% nas waves de compute em shaders `(128, 64)`:** os **296** mesh shaders *bindless* de mundo aberto (`maxVerts=128, maxPrims=64`) agora compilam o passe index-only com `NumThreads=(64,1,1)` (1 única Wave64 por meshlet em vez de 2), eliminando a 2ª Wave64 ociosa (ganho medido de até 19–27% e tempo por dispatch estabilizado em `~19 µs` na RX 580).
  - **Fast-path sem `udiv`/`urem` inteiro 32-bit no Vertex Shader:** substitui divisões inteiras dinâmicas ( ~70 instruções float na GCN4, que não possui divisor inteiro em hardware) por shifts/máscaras (`&` / `FirstbitLo` `>>`) para dispatches 1D (`{N,1,1}`) e 2D potência de 2 (`{64, linhas, 1}`).
  - **Eliminação de Código Morto (DCE) em CS e VS + `%dx.types.Handle`:** remove matemática/loads mortos de vértices no CS (reduzindo shaders como `02fee41a` de `2.731` para `339` instruções, cortando a compilação fria pela metade e acelerando o `precache` completo de `121,4 s` para `67,4 s`, com **2.640** shaders convertidos em modo VS).

## v0.3.1-beta-rx580.2 (2026-12-23): estabilidade em cutscenes, precache Wave64 e cache em RAM

- **Precache completo de shaders `WaveSize(32)` → `WaveSize(64)` (`conv/` → `meshemu-conv.exe`):**
  - Adicionado `--wave64` nativo em Rust ao `meshemu-conv.exe` (`meshemu-conv --wave64 <in> <out>` e `meshemu-conv precache ... --wave64`), inspecionando diretamente o `MinimumExpectedWaveLaneCount` no chunk `PSV0` do container DXIL sem desmontar shaders desnecessários e aplicando a mesma validação de 34 intrínsecos sensíveis a wave/quad/derivadas (saída 10/10 idêntica byte a byte ao `wavefix.exe`).
  - O `precache` agora converte antecipadamente **todos os 64 shaders `WaveSize(32)`** do `pakchunk0-WindowsNoEditor.pak` (`precache\wave64\`, 0 wave-sensíveis, ~4 s para os 64 shaders), eliminando completamente os congelamentos síncronos de ~12 segundos que ocorriam durante cutscenes e novas áreas quando um shader Wave32 inédito era encontrado pela primeira vez.
  - Preserva o cache `precache\` existente quando o formato ABI (`abi10`) não mudou, convertendo apenas os novos alvos (`--wave64`) e gravando marcadores negativos (`.blocked`) para shaders não conversíveis.
- **Cache em RAM com substituição proativa e integração com `ID3D12PipelineLibrary` (`proxy/proxy.cpp`):**
  - Todos os shaders reparados (`precache\lower16`, `cache\lower16`, `precache\wave64`, `cache\wave64`) e marcadores `.blocked` são indexados em RAM na inicialização (e atualizados após o `precache`).
  - `Hk_CreateGraphicsPipelineState`, `Hk_CreateComputePipelineState`, `Hk_CreatePipelineState` e os novos hooks `ID3D12PipelineLibrary::LoadGraphicsPipeline` / `LoadComputePipeline` / `LoadPipeline` substituem o bytecode em memória **antes** de chamar o driver AMD, evitando rejeições de PSO, leituras repetidas em disco e permitindo que o cache de PSOs da própria Unreal Engine armazene os pipelines já corrigidos.
  - Inspeção rápida de `PSV0` em memória (`NeedsWaveRepair`) garante que o reparo de wave só seja tentado em shaders que realmente declaram `WaveSize < WaveLaneCountMin`.
- **Remoção do `D3D12CreateDevice` secundário no `wavefix.exe` (`converter/wavefix.cpp`):**
  - `wavefix fix <in> <out> [target_wave]` agora aceita a largura da wave diretamente por argumento (passada pelo proxy a partir de `g_waveMin`) e grava via arquivo temporário atômico, evitando criar um segundo dispositivo D3D12 no driver durante a execução do jogo.
- **Melhorias de estabilidade D3D12 e redução de I/O (adaptadas de `FF7RebirthLegacyGPUCompat`, licença MIT):**
  - **Barreira `Close() -> COMMON`:** `ID3D12GraphicsCommandList::Close` agora é interceptado e retorna `g_emu.scratch` para `D3D12_RESOURCE_STATE_COMMON` ao fechar listas `DIRECT`, eliminando inconsistências de estado entre múltiplas command lists gravadas em paralelo pela UE4.
  - **Rastreamento de `SetDescriptorHeaps` e `SetProtectedResourceSession`:** invalida root descriptor tables antigas ao trocar descriptor heaps, evitando replay de handles obsoletos no passe de compute.
  - **Retenção de bindings de compute (`BindEmuCompute`):** mantém a root signature e argumentos compute da emulação entre chamadas consecutivas na mesma lista `DIRECT`, reenviando apenas os parâmetros gráficos alterados (`gfxDirty`) e restaurando o estado compute do jogo somente antes de comandos compute reais ou `Close`.
  - **Skip-token PSO seguro e descarte de VRS:** pipelines não-mesh rejeitados pelo hardware após todos os reparos (como os 7 `ReflectionEnvironmentCS` que usam aritmética `half` nativa) recebem um PSO dummy válido cujos draws/dispatches são descartados com segurança em vez de retornar `nullptr` para a UE4; chamadas `RSSetShadingRate` / `RSSetShadingRateImage` são ignoradas quando `VRS tier == 0`.
  - **Redução de I/O em disco:** `DumpMeshPipeline` e `BuildEmu` consultam o índice de `precache\` em RAM (sem escritas redundantes em `dump\` no caminho normal) e `Log()` agrupa `fflush` em janelas de 5 s para não competir com o DirectStorage.

## v0.3.1-beta-rx580.1 (2026-12-19): fork para AMD Polaris / GCN (RX 580)

- **Suporte a DirectX 12 Feature Level `12_0` (`proxy/proxy.cpp`):**
  - `Proxy_D3D12CreateDevice` agora faz fallback `12_2 -> 12_1 -> 12_0` (e `12_1 -> 12_0`), permitindo criar o dispositivo D3D12 em GPUs Feature Level `12_0` como a AMD Radeon RX 580 (Polaris / GCN).
  - `Hk_CheckFeatureSupport(FEATURE_LEVELS)` agora informa `12_1` (`0xC100`) além de `12_2` (`0xC200`) quando solicitado pelo jogo.
  - O log de inicialização da GPU agora registra também `binding tier`, `CR tier`, `ROV` e `wave <min>-<max>` (`OPTIONS` + `OPTIONS1`).
- **Reparo automático de shaders `WaveSize(32)` → `WaveSize(64)` (`converter/wavefix.cpp` + `proxy/proxy.cpp`):**
  - Adicionado `converter/wavefix.cpp` (`meshemu\tools\wavefix.exe`), que desmonta o DXIL via `dxcompiler.dll`, verifica que nenhum dos 34 intrínsecos sensíveis a wave/quad/derivadas está presente (recusando shaders inseguros com código `3`), reescreve os metadados de wave size para o `WaveLaneCountMin` da GPU (`64` na Polaris) e valida/reassina o DXIL.
  - `Hk_CreateComputePipelineState` e `Hk_CreatePipelineState` agora acionam o `wavefix.exe` (com cache em `meshemu\cache\wave64\` e dump em `meshemu\dump\wave64\`) quando a criação do PSO falha após `lower16`.
  - Adicionado timeout de 30 segundos em `RunTool` para evitar travamentos na criação de pipelines.
- **Build e empacotamento (`converter/build.cmd`, `build.ps1`):** compila e inclui `wavefix.exe` em `End\Binaries\Win64\meshemu\tools\` no `.zip` de release.
- **Documentação em PT-BR como idioma principal:** [README.md](README.md), [docs/POLARIS_RX580.md](docs/POLARIS_RX580.md) e versão em inglês em [README.en.md](README.en.md).

## v0.3.1-beta (2026-11-03): drag-and-drop install

- **Install by dragging one folder:** the release zip now mirrors the game folder. Drag its `End` folder
  into the game folder (Steam: Manage → Browse local files) and start the game; no script, Python or
  download. Uninstall by deleting `End\Binaries\Win64\d3d12.dll` and `End\Binaries\Win64\meshemu`.
- **DirectX Shader Compiler bundled:** the package includes the official DXC 1.8.2502 `dxcompiler.dll`
  (open source; its licenses are in `meshemu\tools\dxc-licenses`). `dxil.dll` is no longer needed:
  `meshemu-conv.exe` signs shaders with `dxcompiler.dll`'s own validator when `dxil.dll` is absent, with
  byte-identical results.
- The docs are in `End\Binaries\Win64\meshemu`. `install.ps1` / `uninstall.ps1` remain in the repository for
  a scripted install from a built package (`dist\<name>`).

## v0.3.0-beta (2026-11-03): no Python, mesh shaders precached from the pak

- **Python is no longer needed.** The shader converter is now `meshemu-conv.exe`, a self-contained Rust
  port of `convert.py` (`conv/`) that calls DXC's `dxcompiler.dll` and `dxil.dll` directly. It produces
  byte-identical shaders (checked on the 32 game pairs in VS mode, the fallback scheme, chunked draws and
  16-bit lowering). The installer no longer checks for Python and removes the old `convert.py` and
  `dxasm.exe` from `meshemu\tools`.
- **Precache:** at the first start and after game updates, every mesh shader in the game's pak is converted
  ahead of time, in the background (`meshemu\precache`; about 10 seconds for 3,344 mesh shaders on 40
  threads). New areas and changed settings no longer show missing geometry while their shaders convert.
  2,639 of the mesh shaders run as vertex shaders and are precached; the rest (groupshared memory,
  per-primitive outputs) still convert per pair when the game first uses them. On GPUs without native 16-bit
  ops the game's other 16-bit shaders are lowered ahead of time too.
- A `DispatchMesh` too large for the patch's working buffer is now drawn in several pieces instead of
  losing the groups past the limit. `meshemu.log` shows a `split into N chunks` line when this happens. The
  converted shaders get each piece's group offset, so the game's shaders see their original group ids.
  `ExecuteIndirect` mesh draws are still clamped, because their size is only known on the GPU. The largest
  draw seen in the game fits in the buffer, so this is a safeguard. It is also a step towards a smaller
  working buffer on 4 GB cards. The idea comes from lonewolf0622's DirectMesh (see
  THIRD_PARTY_NOTICES.md).
- The converted shader cache moved to a new format (`*.cs10/.vs10/.meta10`); shaders are reconverted once.

## v0.2.0-beta (2026-10-31): Pascal and earlier GPUs

- Runs on GPUs without native 16-bit shader math, such as Pascal; tested on an NVIDIA Quadro P1000. Before,
  the game crashed with "Fatal error" while loading on these GPUs, because a particle compute shader of its
  own could not be created, and 9 of the 26 mesh shaders stayed invisible.
  - The converter rewrites 16-bit-float typed buffer loads as 32-bit loads (identical results), so all mesh
    shaders convert for every GPU.
  - When the GPU rejects one of the game's own pipelines for needing native 16-bit math, the patch rewrites
    the shader (`convert.py --lower16`, cached in `meshemu\cache\lower16`) and retries.
- The working buffer shrank from 768 MB to 256 MB of VRAM, which matters on 4 GB cards. It now only holds
  triangle indices; the largest draw seen needs about 220 MB.
- Diagnostics: every pipeline the GPU rejects is logged in `meshemu.log` with its shaders' required-feature
  flags, and the shaders are saved to `meshemu\dump\failed\`. The GPU's shader model, 16-bit, ray tracing
  and VRS support are logged at startup.
- The converted shader cache moved to a new format (`*.cs9/.vs9/.meta9`); older cache files are ignored and
  shaders are reconverted once.
- Performance on the P1000 (Lowest, TAA): 24 FPS at 1080p with 50% render scale, 28 FPS at 720p with 66%.

## v0.1.0-beta (2026-10-30)

First public beta.

- `d3d12.dll` proxy: reports feature level 12_2 and mesh shader tier 1 on GPUs that lack them (no game exe
  patch), and emulates `DispatchMesh` and `ExecuteIndirect(DISPATCH_MESH)`.
- Shader converter: runs each mesh shader as a vertex shader and writes the triangle indices with a small
  compute version of it. Shaders that do not fit that pattern fall back to a compute pass that also stores
  the vertices. All 32 mesh/pixel shader pairs seen in testing use the fast path.
- Background conversion with a cache. Pipelines appear as soon as their shaders are converted, without a
  restart.
- Installer and uninstaller with Steam and Epic detection. DXC 1.8.2502 is downloaded from Microsoft's
  release.
- Tested on an NVIDIA TITAN V only: about 42 FPS at 1440p High and 51 FPS at 1080p High at a busy outdoor
  spot.
