# FF7:Rebirth Mesh-Shaderless Patch — Fork para AMD RX 580 (Polaris / GCN)

> **Idioma:** Português (Brasil) | [English (README.en.md)](README.en.md)  
> **Projeto original:** [JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch](https://github.com/JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch) (`v0.3.1-beta`), inicialmente criado por *JamieTheAnything*.  
> **Detalhes técnicos das modificações:** [docs/POLARIS_RX580.md](docs/POLARIS_RX580.md)

Jogue **FINAL FANTASY VII REBIRTH (PC)** em placas de vídeo DirectX 12 **sem suporte a Mesh Shaders** — incluindo placas **AMD Polaris / GCN** como a **Radeon RX 580** (DirectX 12 Feature Level `12_0` + Wave64 fixo).

A versão de PC exige DirectX 12 Ultimate porque renderiza sua geometria usando *mesh shaders*, impedindo o jogo de abrir em GPUs mais antigas. Este patch é uma `d3d12.dll` *drop-in* colocada na pasta do jogo: ela informa suporte a *mesh shaders* ao jogo e traduz cada chamada de desenho em *compute shaders* + *vertex shaders* compatíveis com placas antigas. **Nenhum arquivo original do jogo é modificado.**

> **Status: v0.3.1-beta-rx580.1.**  
> Testado na **AMD Radeon RX 580** (Polaris / GCN, Feature Level `12_0`, Wave64 fixo, sem matemática nativa de 16-bit).  
> O projeto original também foi testado em NVIDIA TITAN V (Volta) e NVIDIA Quadro P1000 (Pascal). Outras GPUs AMD Polaris/GCN (RX 470, RX 480, RX 570, RX 590) e placas Feature Level `12_0`/`12_1` que atendam aos requisitos abaixo também devem funcionar.

---

## O que este fork adiciona em relação ao mod original

O mod original (`v0.3.1-beta`) foi feito para GPUs com **Feature Level `12_1`** e suporte a **Wave32** (como NVIDIA Pascal/Volta). A **RX 580** possui duas limitações extras que impediam o jogo de abrir:

1. **Fallback para DirectX 12 Feature Level `12_0` + spoofing de `12_1` e `12_2`** (`proxy/proxy.cpp`): quando o driver recusa `12_2` e `12_1`, o proxy cria o dispositivo em `12_0` e informa ao jogo suporte a `12_2`/`12_1` e `MeshShaderTier 1`.
2. **Reparo automático de shaders `WaveSize(32)` → `WaveSize(64)`** (`converter/wavefix.cpp` → `wavefix.exe`): quando o driver AMD rejeita um shader SM 6.6 do jogo que declara `[WaveSize(32)]`, o proxy aciona o `wavefix.exe`, que desmonta o DXIL com o `dxcompiler.dll` incluso, verifica se não há nenhuma das 34 instruções dependentes da largura da wave (recusando se não for seguro), altera os metadados para `64`, reassina o shader e salva em cache (`meshemu\cache\wave64\`).
3. **Timeout seguro e diagnóstico estendido da GPU:** timeout de 30 segundos na execução de ferramentas externas e log detalhado dos recursos da GPU (`binding tier`, `CR tier`, `ROV` e `wave 64-64`).

---

## Requisitos

- **Windows 11** ou **Windows 10 versão 22H2 (64-bit)** com a versão PC (Steam ou Epic) de FINAL FANTASY VII REBIRTH. Versões antigas do Windows 10 (1909 ou anteriores) possuem um runtime D3D12 anterior ao DX12 Ultimate e falham na inicialização.
- **GPU DirectX 12** com **Feature Level `12_0` ou superior**, **Shader Model 6.6+** e **Resource Binding Tier 3**, com o driver mais recente disponível.
- Cerca de **300 MB de VRAM** adicionais além do uso normal do jogo (buffer de trabalho de 256 MB do patch). Em placas de 4 GB, use texturas e sombras no mínimo.
- Linux (via Proton/Wine) também é suportado pelo projeto base, mas a compatibilidade varia conforme a distro/driver.

---

## Como instalar (arrastar e soltar)

1. Baixe `FF7R-Mesh-Shaderless-patch-0.3.1-beta-rx580.1.zip` na aba [Releases](../../releases) e feche o jogo.
2. Abra a pasta raiz do **FINAL FANTASY VII REBIRTH** (a pasta que contém `End`, `Engine` e `ff7rebirth.exe`).
   - Na Steam: clique com o botão direito no jogo → **Gerenciar** → **Explorar arquivos locais**.
3. Abra o `.zip` e arraste a pasta **`End`** diretamente para a pasta raiz do jogo. Permita que o Windows mescle as pastas e substitua os arquivos se perguntar.
4. Inicie o jogo normalmente.

Isso instala a `d3d12.dll` e a pasta `meshemu` (conversor `meshemu-conv.exe`, reparador `wavefix.exe`, `dxcompiler.dll` e documentação) em `End\Binaries\Win64`. Não é necessário instalar Python nem rodar nenhum script.

- **Se você já tiver outra `d3d12.dll` (outro mod):** o passo 3 vai substituí-la (por exemplo, mods de spoofing de feature level, que este patch já faz sozinho). Faça backup dela antes se quiser restaurar depois.
- **Primeira execução:** ao abrir o jogo pela primeira vez (e após atualizações do jogo), o patch lê os *mesh shaders* do `.pak` e faz o *precache* em segundo plano (de alguns segundos a ~2 minutos, dependendo da CPU). Geometrias que faltarem nesse momento aparecem sozinhas sem precisar reiniciar. Nas execuções seguintes o carregamento usa o cache salvo em `End\Binaries\Win64\meshemu\precache\` e `cache\`.
- **Reparo Wave64 sob demanda:** na primeira vez que um shader `WaveSize(32)` for carregado em uma área nova, o `wavefix.exe` converte e guarda em `meshemu\cache\wave64\` automaticamente.

---

## Como desinstalar

Feche o jogo e apague:
- `End\Binaries\Win64\d3d12.dll`
- A pasta `End\Binaries\Win64\meshemu\`

---

## Dicas de desempenho (especialmente na RX 580)

- **Resolução:** na RX 580, comece em **720p (`1280×720`)** ou **1080p com escala de resolução reduzida** — diminuir a resolução é o que mais alivia a GPU.
- **Qualidade gráfica:** deixe **Sombras no Baixo** (`sg.ShadowQuality=0`) e **Texturas / Malhas** no Baixo ou Médio (especialmente em modelos de 4 GB de VRAM, já que o jogo quase lota os 4 GB sozinho).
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
