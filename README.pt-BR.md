# FF7:Rebirth Mesh-Shaderless Patch — Fork para AMD RX 580 (Polaris / GCN)

> **Versão em Português** — Para a documentação completa em inglês, veja [README.md](README.md).  
> Para detalhes técnicos das modificações feitas neste fork, veja [docs/POLARIS_RX580.md](docs/POLARIS_RX580.md).

Este é um fork do projeto original [JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch](https://github.com/JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch) (`v0.3.1-beta`), adaptado para rodar **FINAL FANTASY VII REBIRTH (PC)** em placas **AMD Polaris / GCN** como a **Radeon RX 580** (e outras GPUs DirectX 12 limitadas a **Feature Level `12_0`** e **Wave64**).

## O que este fork adiciona em relação ao mod original

O mod original exige GPU com **Feature Level `12_1`** e suporte a **Wave32** (como NVIDIA Pascal/Volta). A **RX 580** só suporta **Feature Level `12_0`** e **Wave64 fixo (`wave 64-64`)**. Este fork resolve os dois bloqueios:

1. **Fallback para DirectX 12 Feature Level `12_0` + spoofing de `12_1` e `12_2`** (`proxy/proxy.cpp`): quando o driver recusa `12_2` e `12_1`, o proxy cria o dispositivo em `12_0` e informa `12_2`/`12_1` e `MeshShaderTier 1` ao jogo.
2. **Reparo automático de shaders `WaveSize(32)` → `WaveSize(64)`** (`converter/wavefix.cpp` → `wavefix.exe`): quando o driver AMD recusa um shader SM 6.6 que declara `[WaveSize(32)]`, o proxy chama o `wavefix.exe`, que verifica se o shader não usa instruções dependentes da largura da wave (recusando se não for seguro), altera os metadados DXIL para `64`, reassina com o `dxcompiler.dll` incluso e salva em cache (`meshemu\cache\wave64\`).
3. **Timeout seguro em ferramentas externas e log estendido da GPU** (`binding tier`, `CR tier`, `ROV`, `wave 64-64`).

## Requisitos

- **Windows 10 (22H2) ou Windows 11 64-bit** com o driver AMD mais recente suportado pela sua placa.
- **GPU DirectX 12** com **Feature Level `12_0` ou superior**, **Shader Model 6.6+** e **Resource Binding Tier 3** (testado na **AMD Radeon RX 580**; também deve funcionar em outras Polaris/GCN como RX 470/480/570/590 e GPUs NVIDIA Pascal/Volta já suportadas pelo upstream).
- Cerca de **300 MB de VRAM livres** adicionais para o buffer de emulação (~256 MB).

## Como instalar (arrastar e soltar)

1. Baixe o arquivo `FF7R-Mesh-Shaderless-patch-0.3.1-beta-rx580.1.zip` na aba **Releases** (ou gere-o com `build.ps1`) e feche o jogo.
2. Abra a pasta raiz do **FINAL FANTASY VII REBIRTH** (onde ficam as pastas `End`, `Engine` e o arquivo `ff7rebirth.exe`).
   - Na Steam: clique com o botão direito no jogo → **Gerenciar** → **Explorar arquivos locais**.
3. Extraia a pasta **`End`** de dentro do `.zip` diretamente para a pasta raiz do jogo, permitindo mesclar pastas e substituir arquivos se solicitado.
4. Inicie o jogo normalmente.

> **Primeira execução:** ao abrir o jogo pela primeira vez, o mod converte os mesh shaders do jogo em segundo plano (pode levar de ~30 segundos a ~2 minutos dependendo do processador). Objetos que faltarem nesse momento aparecem sozinhos sem precisar reiniciar. Nas execuções seguintes tudo já fica em cache (`End\Binaries\Win64\meshemu\precache\` e `cache\`).  
> Na primeira vez que um shader `WaveSize(32)` aparecer em uma área nova, pode haver uma pequena pausa enquanto o `wavefix.exe` converte e salva em `cache\wave64\`.

## Como desinstalar

Feche o jogo e apague:
- `End\Binaries\Win64\d3d12.dll`
- a pasta `End\Binaries\Win64\meshemu\`

Nenhum arquivo original do jogo é alterado.

## Dicas de configuração na RX 580

- Comece em **720p (`1280×720`)** com **Sombras no Baixo** e **Texturas no Baixo/Médio** (especialmente em modelos de 4 GB de VRAM).
- Em caso de erro ou crash, verifique os logs em:
  - `End\Binaries\Win64\meshemu\meshemu.log`
  - `End\Binaries\Win64\meshemu\convert.log`

## Compilando a partir do código-fonte

Requisitos: **Visual Studio 2022+** (com *"Desenvolvimento para desktop com C++"* x64 + Windows SDK), **Rust (`cargo`)** e **Python 3.8+**.

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```

O script baixa o DXC 1.8.2502 automaticamente, compila `d3d12.dll`, `wavefix.exe`, `dxasm.exe` e `meshemu-conv.exe`, e gera o `.zip` pronto para compartilhar na pasta `dist\`.

## Créditos e Licença

- Projeto original por **JamieTheAnything / JimmyMcThiccus** (`FF7-Rebirth-Mesh-Shaderless-patch`).
- Adaptação para AMD Polaris / RX 580 (`12_0` + `wavefix`) mantida neste fork.
- Distribuído sob a licença **GNU General Public License v3.0** ([LICENSE](LICENSE)) com permissão adicional (GPLv3 seção 7) para o DirectX Shader Compiler ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).
