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

### 2. Precache e reparo automático de `WaveSize(32)` → `WaveSize(64)` (`conv/`, `converter/wavefix.cpp` e `proxy/proxy.cpp`)

- **Precache nativo em Rust (`conv/src/pak.rs`, `conv/src/ir.rs`, `conv/src/main.rs`):**
  - `meshemu-conv.exe precache ... --wave64` lê `MinimumExpectedWaveLaneCount` diretamente no chunk `PSV0` de todos os 31.178 shaders do `.pak`, identifica os **64** shaders que declaram `[WaveSize(32)]`, verifica que nenhum dos 34 intrínsecos sensíveis a wave/quad/derivadas está presente e gera os 64 containers `WaveSize(64)` em `meshemu\precache\wave64\` em ~4 segundos (saída byte a byte idêntica ao `wavefix.exe`).
  - Isso elimina completamente os congelamentos síncronos de ~12 s que aconteciam em cutscenes/novas áreas quando o jogo precisava invocar `wavefix.exe` pela primeira vez.
- **`converter/wavefix.cpp` (`meshemu\tools\wavefix.exe`):** utilitário C++17 independente mantido para uso manual e fallback sob demanda:
  - `wavefix scan <in.dxil>` — inspeciona o wave size declarado e informa se é seguro reescrever.
  - `wavefix fix <in.dxil> <out.dxil> [target_wave]` — quando `target_wave` é informado pelo proxy (`64`), não chama `D3D12CreateDevice`, evitando criar um segundo dispositivo D3D12 no driver com o jogo aberto.
- **Cache em RAM + `ID3D12PipelineLibrary` + Estabilidade D3D12 (`proxy/proxy.cpp`):**
  - Shaders reparados (`lower16` e `wave64`) e marcadores negativos (`.blocked`) são indexados em RAM na inicialização e substituídos proativamente **antes** de chamar `Create*PipelineState` e `ID3D12PipelineLibrary::Load*`, eliminando I/O de disco repetido e permitindo que o cache de PSOs da UE4 funcione com os shaders corrigidos.
  - Técnicas de estabilidade adaptadas do projeto [FF7RebirthLegacyGPUCompat](https://github.com/agustinmorantes/FF7RebirthLegacyGPUCompat) (MIT): barreira `Close() -> COMMON` no buffer `scratch` em listas `DIRECT`, rastreamento de `SetDescriptorHeaps`, retenção de bindings de compute (`BindEmuCompute`) entre chamadas consecutivas, descarte de VRS quando `VRS tier == 0` e PSO *skip-token* seguro (`emptycs.hlsl`) para pipelines irrecuperáveis (como os 7 `ReflectionEnvironmentCS` que usam matemática `half` nativa).

### 3. Build e empacotamento (`converter/build.cmd`, `build.ps1`, `VERSION`)

- `converter/build.cmd` compila `wavefix.cpp` junto com `dxasm.cpp` (linkando `d3d12.lib`).
- `build.ps1` inclui `wavefix.exe` em `End\Binaries\Win64\meshemu\tools\` no `.zip` drag-and-drop gerado em `dist\`.

---

## Resultados verificados na AMD Radeon RX 580

Testado em **AMD Radeon RX 580** (Windows, driver `31.0.21927.6001`):

- Criação do dispositivo D3D12 concluída com sucesso via fallback `12_2 -> 12_1 -> 12_0` (`0x00000000`).
- Precache converte **2.639** *mesh shaders* em modo VS + **4** shaders 16-bit rebaixados + **todos os 64 shaders `WaveSize(32)`** (`0` wave-sensíveis) direto do `.pak` (`701` *mesh shaders* convertidos por par sob demanda).
- Todos os **5 modos** do harness de validação D3D12 (`direct`, `indirect`, `indirect3`, `multi`, `batch`) renderizam na RX 580 com cobertura idêntica à referência WARP (`51044 / 51044` pixels cobertos, `0` pixels divergindo > `2/255`).
- Mais de **9,6 milhões** de chamadas `ExecuteIndirect(DispatchMesh)` emuladas em uma única sessão de jogo com `skipped: 0`.
- Tanto `meshemu-conv.exe --wave64` quanto `wavefix.exe` foram verificados como **10/10 idênticos byte a byte** aos shaders gerados durante o jogo.

### Configurações recomendadas para RX 580 (4 GB / 8 GB)

- **Armazenamento:** SSD (preferencialmente NVMe) para evitar pausas de streaming do DirectStorage em cutscenes.
- **Resolução:** `1280×720` (ou `1080p` com escala de resolução reduzida).
- **Sombras:** Baixo (`sg.ShadowQuality=0`).
- **Texturas / Malha Esquelética:** Baixo–Médio (`sg.TextureQuality=1`, `sg.SkeletalMeshQuality=1`), especialmente em modelos de 4 GB de VRAM (o buffer de emulação ocupa ~256 MB).
- **Limite de FPS:** travado em **60 FPS** (ou 30/40 FPS) em vez de ilimitado (`FrameRateLimit=60.000000`), evitando dessincronia e congelamentos de timeline em cutscenes.
