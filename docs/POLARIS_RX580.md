# Notas Técnicas da Adaptação para AMD Polaris / GCN (Radeon RX 580)

Este fork adapta o projeto [JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch](https://github.com/JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch) (`v0.3.1-beta`) para rodar **FINAL FANTASY VII REBIRTH** em placas **AMD Polaris / GCN** como a **Radeon RX 580** (e outras GPUs com DirectX 12 Feature Level `12_0` e Wave64 fixo).

## Por que a versão original (`v0.3.1-beta`) não rodava na RX 580

O mod original foi desenvolvido mirando GPUs como NVIDIA Volta e Pascal, que expõem **DirectX 12 Feature Level `12_1`** e executam **waves de 32 lanes (Wave32)**. Na **AMD Radeon RX 580** (Polaris / GCN 4, driver `31.0.21927.6001`), o hardware reporta:

```text
GPU: shader model 67, native 16-bit ops 0, raytracing tier 0, VRS tier 0, binding tier 3, CR tier 0, ROV 0, wave 64-64
```

Isso gerava **três** incompatibilidades (a primeira já era tratada pelo upstream `v0.2.0+`, e as outras duas foram resolvidas neste fork):

1. **Sem matemática nativa de 16-bit (`Native16BitShaderOps = 0`):** já resolvido pelo upstream com `meshemu-conv --lower16` (`precache\lower16\` e `cache\lower16\`).
2. **Feature Level limitado a `12_0` (sem `12_1` nem `12_2`):** `D3D12CreateDevice` falhava com `DXGI_ERROR_UNSUPPORTED` (`0x887a0004`) tanto para `12_2` (`0xC200`) quanto para `12_1` (`0xC100`), e o jogo também consulta `CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS)` esperando `12_2` e `12_1`.
3. **Execução fixa em Wave64 (`wave 64-64`):** vários shaders Shader Model 6.6 do jogo declaram `[WaveSize(32)]` nos metadados DXIL (`i32 11, !<N>` → `!<N> = !{i32 32}`). O driver AMD Polaris rejeita a criação desses PSOs porque o hardware suporta exclusivamente Wave64.

---

## Resumo das alterações no código

### 1. Fallback para Feature Level `12_0` e spoofing de `12_1` (`proxy/proxy.cpp`)

- **`Proxy_D3D12CreateDevice`:** quando o jogo solicita `D3D_FEATURE_LEVEL_12_2` ou `D3D_FEATURE_LEVEL_12_1` e a criação falha, o proxy agora tenta a sequência `12_2 -> 12_1 -> 12_0` (ou `12_1 -> 12_0`). Quando `12_0` funciona, ativa o spoofing (`g_spoof122 = true`).
- **`Hk_CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS)`:** além de informar `12_2` (`0xC200`) quando pedido, o hook agora também reporta `12_1` (`0xC100`) quando o jogo consulta `{12_1, 12_0}`, retornando `S_OK` com o maior nível solicitado (`12_2` ou `12_1`).
- **Diagnóstico em `HookDevice`:** consulta também `D3D12_FEATURE_D3D12_OPTIONS` e `D3D12_FEATURE_D3D12_OPTIONS1` na inicialização, registrando `binding tier`, `CR tier`, `ROV` e `wave <min>-<max>` em `meshemu.log`.

### 2. Reparo automático de `WaveSize(32)` → `WaveSize(64)` (`converter/wavefix.cpp` e `proxy/proxy.cpp`)

- **`converter/wavefix.cpp` (`meshemu\tools\wavefix.exe`):** utilitário C++17 independente que usa o `dxcompiler.dll` já incluído no pacote (`IDxcUtils`, `IDxcCompiler3`, `IDxcAssembler`, `IDxcValidator` — sem precisar de `dxil.dll`):
  - **Uso em linha de comando:**
    - `wavefix scan <in.dxil>` — inspeciona o wave size declarado e informa se é seguro reescrever.
    - `wavefix fix <in.dxil> <out.dxil>` — reescreve o wave size declarado para o `WaveLaneCountMin` da GPU ativa (consultado via `D3D12_FEATURE_D3D12_OPTIONS1`, padrão `64`), remonta e valida/assina o container DXIL.
  - **Trava de segurança:** inspeciona o LLVM IR desmontado buscando **34 intrínsecos** dependentes de wave, quad ou derivadas (`waveGetLane*`, `waveActive*`, `waveAll`, `waveAny`, `waveReadLane*`, `wavePrefix`, `waveIsFirstLane`, `waveMatch`, `waveMultiPrefix`, `QuadRead*`, `quad*`, `Derivatives`, `derivFine`, `derivCoarse`, `ddx`, `ddy`, `fwidth`). Se encontrar qualquer um deles, recusa a reescrita com código de saída `3` em vez de corromper resultados visuais/matemáticos.
- **Integração no proxy (`proxy/proxy.cpp`):**
  - Execução de ferramentas externas unificada em `RunTool(cmd, priority, timeoutMs)` com proteção de timeout (`TerminateProcess` em `WAIT_TIMEOUT`, limite de 30 segundos para o `wavefix.exe`).
  - Adicionadas `RepairWave64` (salvando shaders corrigidos em `meshemu\cache\wave64\<id>.dxil` e os originais em `meshemu\dump\wave64\<id>.dxil`) e `RepairStreamWave64`.
  - Em `Hk_CreateComputePipelineState` e `Hk_CreatePipelineState` (pipelines não-mesh), se a criação do pipeline continuar falhando após `lower16`, o proxy aciona o `wavefix.exe` e tenta recriar o PSO com os shaders corrigidos.

### 3. Build e empacotamento (`converter/build.cmd`, `build.ps1`, `VERSION`)

- `converter/build.cmd` compila `wavefix.cpp` junto com `dxasm.cpp` (linkando `d3d12.lib`).
- `build.ps1` inclui `wavefix.exe` em `End\Binaries\Win64\meshemu\tools\` no `.zip` drag-and-drop gerado em `dist\`.

---

## Resultados verificados na AMD Radeon RX 580

Testado em **AMD Radeon RX 580** (Windows, driver `31.0.21927.6001`):

- Criação do dispositivo D3D12 concluída com sucesso via fallback `12_2 -> 12_1 -> 12_0` (`0x00000000`).
- Precache converte **2.639** *mesh shaders* em modo VS + **4** shaders 16-bit rebaixados direto do `.pak` (`701` convertidos por par sob demanda).
- **10** shaders do jogo declarados como `WaveSize(32)` encontrados em gameplay foram identificados como seguros, reescritos de `!{i32 32}` para `!{i32 64}`, reassinados, cacheados em `meshemu\cache\wave64\` e aceitos pelo driver AMD (`-> 00000000`).
- Mais de **9,6 milhões** de chamadas `ExecuteIndirect(DispatchMesh)` emuladas em uma única sessão de jogo com `skipped: 0`.
- O `wavefix.exe` recompilado a partir deste repositório foi verificado como **10/10 idêntico byte a byte** aos 10 shaders gerados durante o jogo.

### Configurações recomendadas para RX 580 (4 GB / 8 GB)

- **Resolução:** `1280×720` (ou `1080p` com escala de resolução reduzida).
- **Sombras:** Baixo (`sg.ShadowQuality=0`).
- **Texturas / Malha Esquelética:** Baixo–Médio (`sg.TextureQuality=1`, `sg.SkeletalMeshQuality=1`), especialmente em modelos de 4 GB de VRAM (o buffer de emulação ocupa ~256 MB).
- **VSync / Limite de FPS:** desativado ou travado em 30/60 FPS conforme preferência.
