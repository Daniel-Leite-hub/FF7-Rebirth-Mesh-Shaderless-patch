# FF7:Rebirth Mesh-Shaderless Patch — Fork para AMD RX 580 (Polaris / GCN)

> **Idioma:** Português (Brasil) | [English (README.en.md)](README.en.md)  
> **Projeto original:** [JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch](https://github.com/JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch) (`v0.3.1-beta`), inicialmente criado por *JamieTheAnything*.  
> **Detalhes técnicos das modificações:** [docs/POLARIS_RX580.md](docs/POLARIS_RX580.md)

Jogue **FINAL FANTASY VII REBIRTH (PC)** em placas de vídeo DirectX 12 **sem suporte a Mesh Shaders** — incluindo placas **AMD Polaris / GCN** como a **Radeon RX 580** (DirectX 12 Feature Level `12_0` + Wave64 fixo).

A versão de PC exige DirectX 12 Ultimate porque renderiza sua geometria usando *mesh shaders*, impedindo o jogo de abrir em GPUs mais antigas. Este patch é uma `d3d12.dll` *drop-in* colocada na pasta do jogo: ela informa suporte a *mesh shaders* ao jogo e traduz cada chamada de desenho em *compute shaders* + *vertex shaders* compatíveis com placas antigas. **Nenhum arquivo original do jogo é modificado.**

> **Status: v0.3.1-beta-rx580.3.**  
> Testado na **AMD Radeon RX 580** (Polaris / GCN, Feature Level `12_0`, Wave64 fixo, sem matemática nativa de 16-bit).  
> O projeto original também foi testado em NVIDIA TITAN V (Volta) e NVIDIA Quadro P1000 (Pascal). Outras GPUs AMD Polaris/GCN (RX 470, RX 480, RX 570, RX 590) e placas Feature Level `12_0`/`12_1` que atendam aos requisitos abaixo também devem funcionar.

---

## O que este fork adiciona em relação ao mod original

O mod original (`v0.3.1-beta`) foi feito para GPUs com **Feature Level `12_1`** e suporte a **Wave32** (como NVIDIA Pascal/Volta). A **RX 580** possui limitações extras que impediam o jogo de abrir ou causavam engasgos severos:

1. **Fallback para DirectX 12 Feature Level `12_0` + spoofing de `12_1` e `12_2`** (`proxy/proxy.cpp`): quando o driver recusa `12_2` e `12_1`, o proxy cria o dispositivo em `12_0` e informa ao jogo suporte a `12_2`/`12_1` e `MeshShaderTier 1`.
2. **Precache e reparo automático de todos os 64 shaders `WaveSize(32)` → `WaveSize(64)`** (`conv/` + `converter/wavefix.cpp`): `meshemu-conv.exe precache --wave64` reescreve antecipadamente todos os **64** shaders SM 6.6 do `.pak` que declaram `[WaveSize(32)]` (após verificar que não usam nenhuma das 34 instruções sensíveis à largura de wave/quad/derivadas), eliminando congelamentos de ~12 s durante cutscenes e novas áreas. `wavefix.exe` permanece como fallback sob demanda sem criar dispositivo D3D12 secundário.
3. **Cache em RAM + `pso_cache.bin` (`ID3D12PipelineLibrary1`) + deduplicação de CS:** shaders reparados (`wave64` e `lower16`) ficam em RAM e os PSOs emulados compilados pelo driver (`cs`, `gfx` e `null`) são persistidos em `meshemu\pso_cache.bin` (`51 ms -> 0,086 ms` na recarga) e deduplicados por `(computeRs, ms)`.
4. **Otimizações GCN4 / Wave64 e hot path *lock-free*:** `NumThreads=(64,1,1)` nos 296 mesh shaders `(128, 64)` de mundo aberto (-50% waves de compute), *fast-path* sem divisão inteira 32-bit (`udiv`/`urem`) no Vertex Shader, DCE de código morto nos `.dxil`, zero locks/alocações no caminho de draw e retenção *lazy* de estado gráfico/compute (+ técnicas de estabilidade D3D12 adaptadas de `FF7RebirthLegacyGPUCompat`, MIT).

---

## Requisitos

- **Windows 11** ou **Windows 10 versão 22H2 (64-bit)** com a versão PC (Steam ou Epic) de FINAL FANTASY VII REBIRTH. Versões antigas do Windows 10 (1909 ou anteriores) possuem um runtime D3D12 anterior ao DX12 Ultimate e falham na inicialização.
- **GPU DirectX 12** com **Feature Level `12_0` ou superior**, **Shader Model 6.6+** e **Resource Binding Tier 3**, com o driver mais recente disponível.
- Cerca de **300 MB de VRAM** adicionais além do uso normal do jogo (buffer de trabalho de 256 MB do patch). Em placas de 4 GB, use texturas e sombras no mínimo.
- Linux (via Proton/Wine) também é suportado pelo projeto base, mas a compatibilidade varia conforme a distro/driver.

---

## Como instalar (arrastar e soltar)

1. Baixe `FF7R-Mesh-Shaderless-patch-0.3.1-beta-rx580.3.zip` na aba [Releases](../../releases) e feche o jogo.
2. Abra a pasta raiz do **FINAL FANTASY VII REBIRTH** (a pasta que contém `End`, `Engine` e `ff7rebirth.exe`).
   - Na Steam: clique com o botão direito no jogo → **Gerenciar** → **Explorar arquivos locais**.
3. Abra o `.zip` e arraste a pasta **`End`** diretamente para a pasta raiz do jogo. Permita que o Windows mescle as pastas e substitua os arquivos se perguntar.
4. Inicie o jogo normalmente.

Isso instala a `d3d12.dll` e a pasta `meshemu` (conversor `meshemu-conv.exe`, reparador `wavefix.exe`, `dxcompiler.dll` e documentação) em `End\Binaries\Win64`. Não é necessário instalar Python nem rodar nenhum script.

- **Se você já tiver outra `d3d12.dll` (outro mod):** o passo 3 vai substituí-la (por exemplo, mods de spoofing de feature level, que este patch já faz sozinho). Faça backup dela antes se quiser restaurar depois.
- **Primeira execução:** ao abrir o jogo pela primeira vez (e após atualizações do jogo), o patch lê os shaders do `.pak` e faz o *precache* completo em segundo plano — incluindo os *mesh shaders*, `--lower16` e todos os **64** shaders `--wave64` (de alguns segundos a ~2 minutos, dependendo da CPU). Nas execuções seguintes os shaders reparados são carregados direto para a memória RAM na inicialização, sem travas durante gameplay ou cutscenes.

---

## Como desinstalar

Feche o jogo e apague:
- `End\Binaries\Win64\d3d12.dll`
- A pasta `End\Binaries\Win64\meshemu\`

---

## Dicas de desempenho (especialmente na RX 580)

- **Instale o jogo em um SSD (preferencialmente NVMe):** o FF7 Rebirth usa **DirectStorage** para streaming intenso de `.ucas` e vídeos `.emov` em cutscenes. Em HDs mecânicos a cena pode pausar por segundos esperando leitura de disco enquanto o FPS e o som continuam ativos.
- **Trave o limite de FPS em 60 (ou 30/40):** evite deixar a taxa de quadros ilimitada (`FrameRateLimit=0`), pois FPS destravado causa pausas e dessincronia em cutscenes na Unreal Engine 4.
- **Resolução:** na RX 580, comece em **720p (`1280×720`)** ou **1080p com escala de resolução reduzida** — diminuir a resolução é o que mais alivia a GPU.
- **Qualidade gráfica (fundamental para estabilizar o `ms`):** deixe **Sombras** e **Folhagem** no Baixo (`sg.ShadowQuality=0`, `sg.FoliageQuality=0`) e **Distância de Visão / Malhas Estáticas / Efeitos / Pós-processamento / Sombreamento** no Médio-Baixo (`=1` em `GameUserSettings.ini`). Opções em `=3` (Alto/Ultra) multiplicam os grupos de meshlets LOD0 em áreas abertas e causam grandes oscilações de `ms` ao girar a câmera.
- **Use TAAU em vez de FSR em escala 100%:** em resolução nativa, o TAAU costuma ser 8–9% mais leve que o FSR.
- **Mantenha a GPU refrigerada:** a emulação de *mesh shaders* usa bastante computação e pode causar *thermal throttling* se a curva de ventoinha estiver muito baixa.

---

## Solução de problemas

- `End\Binaries\Win64\meshemu\meshemu.log`: registra criação do dispositivo D3D12, recursos da GPU, pipelines convertidos e chamadas emuladas.
- `End\Binaries\Win64\meshemu\convert.log`: registra o resultado do *precache*, conversões de *mesh shaders*, rebaixamento 16-bit (`lower16`) e reparos do `wavefix.exe`.
- **Geometria sumindo:** confirme no `convert.log` se aparece o resumo `precache:` com os shaders convertidos.
- **Crash com "Fatal error":** procure linhas `pipeline creation failed` no `meshemu.log`; os shaders rejeitados ficam salvos em `meshemu\dump\failed\`. Anexe ambos ao abrir uma *issue*.
- **Perfilamento de GPU:** crie um arquivo vazio chamado `meshemu\profile.txt` antes de abrir o jogo para registrar tempos de GPU da emulação no `meshemu.log`.

---

## Como funciona

- **Spoofing de capacidades (`proxy/proxy.cpp`):** quando a GPU recusa Feature Level `12_2` (ou `12_1` em placas `12_0` como a RX 580), o dispositivo faz fallback `12_2 -> 12_1 -> 12_0` e informa ao jogo suporte a `12_2`/`12_1` e `MeshShaderTier 1`.
- **Conversão de Mesh Shaders (`conv/` → `meshemu-conv.exe`):** reescreve os *mesh shaders* no nível DXIL e reassina via `dxcompiler.dll`. Os *mesh shaders* do jogo calculam vértice e primitiva por thread sem compartilhamento complexo, permitindo rodar o próprio shader como *vertex shader* junto de um *compute shader* enxuto que gera apenas os índices dos triângulos (*precache* de 2.639 shaders direto do `.pak`; os demais convertem por par MS+PS sob demanda).
- **Rebaixamento de 16-bit (`--lower16`):** em GPUs sem `Native16BitShaderOps` (como Polaris e Pascal), leituras tipadas de `float16` são reescritas para `float32` sem perda de precisão.
- **Reparo WaveSize(32) → WaveSize(64) (`converter/wavefix.cpp` → `wavefix.exe`):** desmonta shaders rejeitados pelo driver Wave64, garante que nenhum dos 34 intrínsecos sensíveis à largura da wave/quad/derivadas está presente, altera `!{i32 32}` para `!{i32 64}` (ou o `WaveLaneCountMin` da GPU ativa), valida/assina o DXIL e salva em `meshemu\cache\wave64\`.
- **Tradução de desenhos (`proxy/proxy.cpp`):** cada `DispatchMesh` / `ExecuteIndirect(DISPATCH_MESH)` é traduzido em `Compute Pass (índices) -> Barreira -> DrawIndexed` reaproveitando os argumentos indiretos do próprio jogo.

Consulte [docs/POLARIS_RX580.md](docs/POLARIS_RX580.md) para os detalhes da adaptação RX 580 e [docs/DESIGN.md](docs/DESIGN.md) para o documento de arquitetura do projeto original (em inglês).

---

## Compilando a partir do código-fonte

Requisitos: **Visual Studio 2022 ou mais recente** com *"Desenvolvimento para desktop com C++"* (ferramentas x64 + Windows SDK), **Rust (`cargo`)** e **Python 3.8+**.

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```

O script baixa automaticamente o DXC `1.8.2502` em `third_party\dxc`, compila `proxy\d3d12.dll`, `conv\target\release\meshemu-conv.exe`, `converter\dxasm.exe` e `converter\wavefix.exe`, e gera o pacote `.zip` pronto para arrastar e soltar em `dist\`.

---

## Aviso Legal

Projeto não oficial feito por fãs, sem afiliação ou endosso da Square Enix, AMD, NVIDIA ou Microsoft. FINAL FANTASY é marca registrada da Square Enix. Você precisa da sua própria cópia do jogo. Este repositório não contém código nem dados do jogo: todos os shaders são extraídos e convertidos localmente na sua máquina. Use por sua conta e risco.

## Licença

[GNU General Public License v3.0](LICENSE), com permissão adicional (GPLv3 seção 7) para combinação com o DirectX Shader Compiler da Microsoft em tempo de execução. Detalhes e componentes de terceiros em [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
