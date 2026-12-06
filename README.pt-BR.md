<div align="center">

<img src="docs/icon/icon_1024.png" alt="Ícone do PokeV-Recomp" width="140">

<a href="https://recomplauncher.com/game/pokev-recomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

# PokeV-Recomp (SV Recomp)

**Port nativo para PC e recompilador estático de *Pokémon Violet* e *Pokémon Scarlet* (v4.0.0), rodando diretamente sobre Vulkan.**

[![Release v0.11.0](https://img.shields.io/badge/release-v0.11.0-f5c84c?style=flat-square)](https://github.com/didslima/PokeV-Recomp/releases/tag/v0.11.0)
[![Plataformas](https://img.shields.io/badge/plataformas-Windows%20x64%20%7C%20Linux%20x86__64-2563eb?style=flat-square)](#downloads)
[![Licença: MIT](https://img.shields.io/badge/licen%C3%A7a-MIT-10b981?style=flat-square)](LICENSE)

[English](README.md) · **Português (Brasil)**

[Downloads](#downloads) ·
[Novidades](#novidades--v0110) ·
[Recursos](#recursos) ·
[Como jogar](#como-jogar) ·
[Relatar um problema](../../issues) ·
[Releases](../../releases)

</div>

---

> [!WARNING]
> **Projeto em desenvolvimento: espere bugs e crashes.**
> O PokeV-Recomp ainda está em fase inicial. Mesmo nos testes feitos por mim e por amigos aparecem falhas gráficas,
> quedas de desempenho e travamentos, e você provavelmente vai encontrar outros. Peço paciência, e que nos ajude
> [relatando bugs e crashes](../../issues) (com o arquivo `logs/play.log`, quando possível): cada relato ajuda a
> melhorar o projeto.
>
> **O desenvolvimento vai andar mais devagar por um tempo**, porque meu foco principal agora é o
> [PokeL-ARecomp](https://github.com/fabioschmidt01/PokeL-ARecomp).

## Novidades — v0.11.0

O **PokeV-Recomp v0.11.0** ([notas da release](docs/releases/v0.11.0.md)) traz melhorias importantes de desempenho, controles granulares de World Detail, correção no contador de FPS e endurecimento de segurança no **Nextendo Online (BETA)**:

- **Otimização do Vertex Cache ([#83](../../pull/83)):** tabela do vertex cache expandida para 32.768 faixas com expiração após 30 segundos de inatividade (ajustada à taxa de quadros medida), buscas sem lock e proteção para o replay de vetores de movimento do DLAA, evitando perda progressiva de desempenho em sessões longas.
- **Controles granulares de World Detail e scan cadenciado ([#79](../../pull/79)):** divide World Detail no menu F1 em ajustes independentes (objetos distantes, prédios distantes, terreno detalhado, modelos e árvores) e cadencia o scan de visão distante entre telas de carregamento, eliminando leituras contínuas de ~20 s após cada load.
- **Correção do contador de FPS ([#91](../../pull/91)):** corrige o bug em que o overlay de FPS ficava travado em `"29 FPS"` após um hitch, chaveando o cache do overlay no texto efetivamente exibido.
- **Toggle opcional e endurecimento do Nextendo Online (BETA) ([#97](../../pull/97), [#94](../../pull/94)):**
  - Novo toggle explícito **Enable Nextendo Online (BETA)** na aba Online do launcher (**desativado / `net_enabled = 0` por padrão**, inclusive em instalações novas — o modo offline continua sendo o padrão).
  - Desativar o toggle encerra a sessão imediatamente, limpa credenciais em memória (`OPENSSL_cleanse`), remove arquivos temporários de CA gRPC, fecha sockets TCP/UDP ativos do guest e bloqueia corridas de OAuth/refresh em andamento.
  - Timeout de I/O HTTPS do login Nextendo elevado para 30 s com `SSL_MODE_AUTO_RETRY` e tratamento limpo de `WANT_READ`/`EINTR`, mantendo intacta a validação completa de certificados TLS.
- **Diagnóstico e ferramentas de desenvolvimento ([#95](../../pull/95), [#96](../../pull/96)):** registro numérico de códigos de erro `ApplicationErrorArg` (`0x1014`) sob `LARECOMP_NET_TRACE=1` e ferramenta passiva de captura para investigação de Link Battle (`tools/za/link_battle_exp.py`).

*(Recursos anteriores da [`v0.10.0`](docs/releases/v0.10.0.md) e versões prévias continuam incluídos; `GAMELIB_ID` (`65ac11c64c56a0bb`) permanece inalterado, sem exigir recompilação do código do jogo.)*

## Downloads

| Plataforma | Pacote | Observações |
|---|---|---|
| **Linux x86_64** | [`PokeV-Recomp-linux-x86_64.AppImage`](https://github.com/didslima/PokeV-Recomp/releases/download/v0.11.0/PokeV-Recomp-linux-x86_64.AppImage) | AppImage portátil (base `GLIBC_2.35`), inclui `zaimport` e `zaprompts` |
| **Windows x64** | [`PokeV-Recomp-windows-x64.zip`](https://github.com/didslima/PokeV-Recomp/releases/download/v0.11.0/PokeV-Recomp-windows-x64.zip) | ZIP portátil compilado com MSYS2 UCRT64 e .NET 8 |
| **Checksums** | [`SHA256SUMS`](https://github.com/didslima/PokeV-Recomp/releases/download/v0.11.0/SHA256SUMS) | Verificação de integridade dos downloads |
| **Notas da Release** | [`docs/releases/v0.11.0.md`](docs/releases/v0.11.0.md) | Changelog completo, aviso BETA e limitações conhecidas |

> [!NOTE]
> Os downloads oficiais são publicados para **Linux x86_64** e **Windows x64**. Compilações de macOS (Apple Silicon) são validadas no CI, mas ainda não há pacote de release para macOS.

<p align="center">
  <img src="docs/start_screen.jpg" alt="Tela inicial e launcher do PokeV-Recomp" width="820">
</p>

<details>
<summary><strong>Histórico de releases anteriores (v0.0.23 – v0.8.0)</strong></summary>

> - **[v0.6.0](../../releases/tag/v0.6.0):**
>   - **Seção Cheats (`PKHeX.Core`, [#76](../../pull/76)):** Nova aba **Cheats** no launcher com seletor independente
>     **Pokémon Violet** / **Pokémon Scarlet**, categorias, busca, edição manual clicável de quantidade (`1–999`, além
>     dos botões `±10`), **Aplicar** / **Aplicar tudo na categoria**, backup automático datado
>     (`backup-YYYYMMDD-HHMMSS`) e validação `SwishCrypto` para **Master Balls**, **Golden Bottle Caps**,
>     **Rare Candies**, **Ability Capsules**, **Ability Patches** e **Todas as TMs**.
> - **[v0.5.0](../../releases/tag/v0.5.0):**
>   - **Abas Independentes Saves e Files ([#75](../../pull/75)):** `Saves` e `Files` têm seus próprios seletores
>     **Pokémon Violet** / **Pokémon Scarlet**, independentes da aba `Play` (gerenciando `save/` vs `save/scarlet/`,
>     backups, importação/exportação, diretórios por jogo, cache de build, contagem de DLCs e `Game Font` compartilhada).
>   - **Mods Compartilhados com Preferências por Jogo:** `mods/<nome>/romfs` segue como biblioteca compartilhada com
>     ordem determinística (`mods_order`), chave global (`mods_off`) e chaves independentes por jogo
>     (`mods_violet_off`, `mods_scarlet_off` em `larecomp.ini`, retrocompatível com `v0.4.0`).
>   - **Configurações Globais:** gráficos, áudio, controles, desempenho e interface valem globalmente para os dois jogos.
> - **[v0.4.0](../../releases/tag/v0.4.0):**
>   - **Seletor Nativo Violet / Scarlet e Coexistência ([#74](../../pull/74)):** Escolha entre **Pokémon Violet 4.0.0**
>     e **Pokémon Scarlet 4.0.0** diretamente no launcher (`active_game` em `larecomp.ini`, `--game-slot`) na mesma
>     pasta de dados, com saves independentes (`save/save_0` vs `save/scarlet/save_0`) e DLC (`aoc/<title_id>.bin`),
>     preservando retrocompatibilidade não destrutiva com instalações `v0.3.0`.
>   - **Cache Compartilhado Content-Addressed:** Chunks C em comum são compilados uma única vez em
>     `cache/objects/<env_hash>/<source_hash>.o` e reutilizados entre ambos os jogos (~99,88% de reuso em benchmark
>     real, `gamebuild` `473s` → `111s`).
> - **[v0.3.0](../../releases/tag/v0.3.0):** Adicionado suporte a **Pokémon Scarlet 4.0.0** (`421C5411B487EB4D`) ([#73](../../pull/73))
>   com isolamento de saves (`save/scarlet/save_0`).
> - **[v0.2.0](../../releases/tag/v0.2.0):**
>   - **Gráficos e Renderização:** correções de vetores de movimento no DLAA para linhas pretas em chefes de Tera Raid
>     ([#66](../../pull/66)); correções na câmera de captura de Tera Raid e em clipes/câmera interna a 60 fps
>     ([#65](../../pull/65), [#59](../../pull/59), [#61](../../pull/61)); depth clamp no chão da Poké Bola
>     ([#57](../../pull/57)), correção de expressões faciais em storage snapshots ([#60](../../pull/60)) e otimização de
>     spin de espera do kernel ([#58](../../pull/58)); melhorias de renderização ultrawide e apresentação cinemática
>     preservando a proporção nativa 16:9 com barras pretas opacas (pillarbox/letterbox) para cutscenes pré-renderizadas
>     e vídeos Bink planares em telas 32:9, 21:9 e 16:10, mantendo o gameplay em largura total ([#67](../../pull/67),
>     [#69](../../pull/69); `LARECOMP_WIDE_MOVIE_BOX=0` desativa).
>   - **Suporte ao Linux e Multiplataforma:** distribuição atualizada do `PokeV-Recomp-linux-x86_64.AppImage` com
>     verificação `SHA256SUMS`, auto-atualizador ZIP no Windows ([#63](../../pull/63)), trabalho contínuo na integração com
>     o RecompLauncher (*em desenvolvimento*: suporte opt-in incluído no [#50](../../pull/50) e validado no Linux, com
>     validação completa multiplataforma ainda em andamento) e melhorias contínuas de compatibilidade entre Linux,
>     Windows e macOS (builds de Linux e Windows são publicadas em [Releases](../../releases); builds de macOS ainda não
>     foram lançadas).
>   - **Atualizar da v0.1.0/v0.1.1 aciona uma recompilação única do código do jogo (`GAMELIB_ID` atualizado para correções a 60 fps).**
> - **[v0.1.1](../../releases/tag/v0.1.1):** verificador assíncrono de atualizações e modal de notas de lançamento
>   ([#54](../../pull/54), [#62](../../pull/62)), canal de pré-lançamento ([#56](../../pull/56)) e auto-atualizador do
>   AppImage no Linux com verificação SHA-256 ([#55](../../pull/55)).
> - **v0.1.0:** integração com o RecompLauncher (*em desenvolvimento*; `recomplauncher.json`, `--prepare` / `--play`, suporte a saves e
>   pasta de dados; [#50](../../pull/50)), reflexos na água (SSPR e planar) com opções no F1 e correções em cachoeiras
>   / água distante ([#44](../../pull/44)), correção do salto de Miraidon/Koraidon a 60 fps ([#48](../../pull/48)),
>   estabilidade de quadros em sessões longas e DLAA ([#45](../../pull/45)), correção de letras faltando no mapa /
>   storage overlap ([#46](../../pull/46)) e staging de UBOs em compute de pools secundários ([#43](../../pull/43),
>   [#27](../../issues/27)). **O código do jogo é recompilado uma vez (10-30 min) ao atualizar da v0.0.30.**
> - **v0.0.30:** contorno para a parada da GPU em placas NVIDIA quando um golpe do tipo Água Terastalizado mostra o
>   efeito (`GPU did not finish submission ...`, Xid 109 no kernel; visto com o Water Spout do Kyogre): um draw de
>   partículas desse efeito passa a usar o vertex shader equivalente do draw anterior ([#22](../../issues/22),
>   [detalhes](docs/issue-22-gpu-hang.md); `LARECOMP_ISSUE22_FIX=0` desliga). A causa não é conhecida, e só foi
>   testado numa NVIDIA RTX 5070 Ti no Linux. O gerador do código do jogo agora resolve tabelas de salto cuja
>   verificação de limite fica longe do salto, provável causa dos crashes `no function at 7001d1e7a8` / `...8c8`
>   ([#42](../../pull/42), para [#18](../../issues/18) / [#19](../../issues/19); ainda não confirmado jogando).
>   **O código do jogo é recompilado uma vez (10-30 min) ao atualizar da v0.0.29.**
> - **v0.0.29:** F1 > Detalhe do mundo e otimizações de taxa de quadros em detalhe alto ([#17](../../pull/17),
>   [#25](../../pull/25)), quadros pretos / transparentes ao apertar "Battle" corrigidos ([#26](../../pull/26)), som da
>   tela de título via `hwopus` + `libopus` ([#28](../../pull/28)), DLAA com movimento por personagem, correção de
>   grade em fades e interface após o resolve ([#29](../../pull/29)), substituição resiliente do `lasgame.dll` no
>   Windows ([#31](../../pull/31)), diagnósticos automáticos de GPU / placas AMD ([#35](../../pull/35),
>   [#36](../../pull/36)) e identidade / CI multiplataforma do `PokeV-Recomp` ([#30](../../pull/30),
>   [#32](../../pull/32)–[#40](../../pull/40)). **Não precisa recompilar o jogo ao atualizar da v0.0.28.**
> - **v0.0.28, 12 pull requests da comunidade:** crash ao entrar em cidades corrigido, sem triângulos pretos /
>   esticados perto dos NPCs e na tempestade de areia e neblina, NPCs com sobrancelhas de perto, céu sem faixas,
>   animações da interface na velocidade certa a 60 fps, oclusão ambiente e luz indireta funcionando, zona morta dos
>   analógicos (lupa do mapa / viagem rápida), NVIDIA DLAA, ultrawide 32:9 e opções no F1 de quantas pessoas aparecem
>   e até onde os modelos mantêm o detalhe máximo (por [Atterax](https://github.com/Atterax) e
>   [didslima](https://github.com/didslima), #5 a #16).
> - **O cabelo não brilha mais em roxo / ciano** (achado e corrigido por [Atterax](https://github.com/Atterax),
>   [#4](../../pull/4)). Ainda faltam algumas salvaguardas nessa correção.
> - **Velocidade normal abaixo de 60 fps**: acabou a câmera lenta a 40-50 fps.
> - **Sem os pontinhos brancos** nas bordas dos triângulos em placas Intel e AMD.
> - **Linux**: pasta de dados própria do PokeV-Recomp, e arquivos de outros jogos são recusados em vez de compilados
>   por cima (por [didslima](https://github.com/didslima), [#2](../../pull/2)).
> - A versão suportada do jogo aparece corretamente como **4.0.0** (relatado por Atterax, [#3](../../issues/3)).

</details>

O **PokeV-Recomp** (SV Recomp) transforma o código de Nintendo Switch de *Pokémon Violet* e *Pokémon Scarlet* em um programa nativo de
64 bits para Windows (e Linux, quase sem teste). O código de máquina ARM64 do jogo é traduzido antecipadamente para C e compilado para x86-64 no
seu próprio PC. Os serviços do sistema operacional do Switch, o sistema de arquivos, o áudio e os gráficos NVN são
reimplementados sobre o Vulkan.

**Nenhum emulador roda enquanto você joga.** O código do jogo executa de forma nativa no seu processador e na sua placa
de vídeo.

> [!IMPORTANT]
> **Você precisa da sua própria cópia do jogo.** O PokeV-Recomp não inclui código do jogo, ROM, asset, textura, fonte
> nem chave de criptografia, e nunca vai incluir. Você fornece os arquivos do jogo que possui; a recompilação acontece
> localmente na sua máquina.

---

## Estado atual

Este é um port inicial, em desenvolvimento. O jogo inicia, carrega um save e é jogável no mundo aberto, mas não está
terminado e só foi testado em uma máquina (Intel Arc B580, Xeon E5-2650 v4, Windows 10).

**Problemas conhecidos**

- A taxa de quadros é instável no mundo aberto (em torno de 40 fps na máquina de teste, com quedas), e há travadinhas
  na primeira vez que cada shader é compilado.
- Tanto *Pokémon Violet* 4.0.0 quanto *Pokémon Scarlet* 4.0.0 são suportados pelo mesmo executável e podem coexistir
  na mesma pasta de dados usando o seletor **Pokémon Violet | Pokémon Scarlet** no launcher:
  - Instalações existentes da v0.3.0 em `extracted/` são preservadas no lugar sem migração; o segundo jogo fica em
    `games/scarlet/` (ou `games/violet/` caso `extracted/` já contenha Scarlet).
  - Saves (`save/save_0` para Violet, `save/scarlet/save_0` para Scarlet) e DLC (`aoc/<title_id>.bin`) são isolados.
  - Objetos compilados em comum são compartilhados em `cache/objects/<env_hash>/<source_hash>.o` (chaveados por
    compilador, flags, headers e SHA-256 do C gerado), enquanto `gamelib_entry` e `lasgame` permanecem por jogo —
    preparar o segundo jogo reutiliza ~99,9% dos objetos compilados.
  - `mods/` e `larecomp.ini` continuam compartilhados na pasta de dados.
- **O Linux quase não foi testado.** As releases incluem um AppImage compilado automaticamente a partir do mesmo
  código. Um contribuidor o abriu e conferiu a preparação no Bazzite (RTX 5070 Ti); ninguém relatou uma sessão de
  jogo completa ainda. Relatos são bem-vindos ([docs/linux.md](docs/linux.md) lista o
  que incluir).
- **Distorção de proporção na foto de perfil do personagem** (*Em aberto / Necessita investigação*):
  - **Local**: Tela do Formulário de Matrícula da Academia Uva (*Uva Academy Enrollment Application*), no início do jogo.
  - **Descrição e reprodução**: Durante a criação de personagem no início do jogo, a foto de perfil do personagem aparece achatada/distorcida.
  - **Comparação e classificação**: Reproduz de forma idêntica com e sem `LARECOMP_WIDE_MOVIE_BOX=0` (problema preexistente, sem relação com a correção de cutscenes ultrawide).
  - **Investigação sugerida**: Rastrear as dimensões da textura da foto de perfil, o caminho de upload e o comportamento de viewport/escala na renderização.

Cada correção e o estado da sua validação ficam registrados em
[HISTORICO_CORRECOES_E_DESENVOLVIMENTO.md](HISTORICO_CORRECOES_E_DESENVOLVIMENTO.md).

---

## Recursos

### Launcher e Gerenciamento de Jogos
- **Suporte a Pokémon Scarlet e Violet (`v0.3.0`–`v0.4.0`)**: Seletor nativo **Pokémon Violet | Pokémon Scarlet** no RecompLauncher (`4.0.0` + DLC) na mesma pasta de dados, reaproveitando ~99,9% dos objetos C compilados (`cache/objects/`).
- **Exibição do Time Pokémon (Melhorado na `v0.6.1`)**: Exibe todos os 6 slots do time (`PK9` stride `0x158`) com isolamento de saves por jogo, sprites extraídos da RomFS em tempo de execução (`trpmcatalog` + decodificação BC2/BC3/BC7), mapeamento de formas e fallback de Poké Ball.
- **Gerenciamento de Cheats (Introduzido na `v0.6.0`)**: Aba dedicada **Cheats** com `PKHeX.Core`, seletor independente Violet/Scarlet, categorias, busca, edição manual de quantidade (`1–999` + `±10`), aplicação em lote, backups automáticos datados e validação `SwishCrypto` para Master Balls, Rare Candies, Golden Bottle Caps, Ability Capsules/Patches e todas as TMs legais.
- **Exp. Candies e Shiny Charm (Adicionados na `v0.7.0`)**: quantidade de Exp. Candy XS–XL (`1–999`) e um toggle ON/OFF do Shiny Charm lido do save. Desligar só é permitido com a Pokédex de Paldea incompleta, e nunca altera flags de evento.
- **Trade Evolution → Level Evolution (Adicionado na `v0.8.0`)**: Toggle de sessão em **F1 → Cheats** durante o jogo (começa desativado, nunca salvo em configuração ou save, separado do editor de save offline do launcher) que habilita todas as 16 rotas de evolução por troca via level-up, preservando os itens segurados exceto King's Rock em Slowpoke Kantonian → Slowking.
- **Gerenciamento de Saves (`v0.5.0`)**: Abas independentes **Saves** e **Arquivos** gerenciando `save/` (Violet) e `save/scarlet/` (Scarlet), backups datados, importação/exportação e diretórios por jogo.
- **Gerenciamento de Mods (`v0.5.0`)**: Biblioteca compartilhada `mods/<nome>/romfs` com ordem determinística (`mods_order`), chave global (`mods_off`) e chaves independentes por jogo (`mods_violet_off`, `mods_scarlet_off`). A tradução para português do Brasil da [PKG Traduções](https://pkgtraducoes.com.br/) instala-se assim (não vem incluída: baixe com eles).
- **Configurações Globais e Atualizações Automáticas**: Gráficos, áudio, controles, desempenho e interface aplicam-se globalmente; o verificador assíncrono suporta atualizações verificadas por SHA-256 no Linux AppImage e Windows ZIP.

### Desempenho e Gráficos (Menu F1)
- **Desempenho**: Alvo de 30 ou 60 fps, escala de resolução interna com resolução dinâmica opcional e descompactação de texturas em múltiplas threads escalada pela CPU.
- **Gráficos**: Bilinear, AMD FSR 1, Intel XeSS, AMD FSR 2 (temporal), SMAA, oclusão de ambiente (XeGTAO), luz indireta, reflexos na água (SSPR e planar), opções de sombra, HDR e suporte a pacotes de texturas HD (`textures/hd/`).
- **Controles**: Controles via SDL3 (Xbox, DualShock 4, DualSense, Switch Pro Controller, Steam Deck) e teclado + mouse com teclas configuráveis.

---

## Versões suportadas

| Jogo | Title ID | Versão | Build ID (`main`) | Estado |
|---|---|---|---|---|
| **Pokémon Violet** | `01008F6008C5E000` | **4.0.0** (update v786432) | `709BFD6611529864` | Suportado |
| **Pokémon Scarlet** | `0100A3D008C5C000` | **4.0.0** (update v786432) | `421C5411B487EB4D` | Suportado |

---

## Requisitos

| Componente | Mínimo esperado (não testado) | Testado |
|---|---|---|
| **Sistema operacional** | Windows 10/11 64 bits, ou Linux x86-64 com glibc 2.35+ | Windows 10 |
| **Processador** | x86-64 com AVX2, 4 núcleos | Intel Xeon E5-2650 v4 (12 núcleos / 24 threads) |
| **Placa de vídeo** | Vulkan 1.3, 4 GB de memória de vídeo | Intel Arc B580 (12 GB) |
| **Memória** | 8 GB | 16 GB |
| **Armazenamento** | ~15 GB livres | SSD |

---

## Como jogar

1. Baixe o `PokeV-Recomp-windows-x64.zip` na página de [Releases](../../releases) (Linux:
   `PokeV-Recomp-linux-x86_64.AppImage`, sem teste - dê permissão de execução e abra; os passos abaixo são os mesmos).
2. Extraia em uma pasta com permissão de escrita (por exemplo `C:\Jogos\PokeV-Recomp`).
3. Tenha em mãos a sua própria cópia do jogo, de um destes jeitos:
   - o jogo extraído (pastas `exefs` e `romfs`) na versão **4.0.0** - sem precisar de keys; ou
   - o seu dump: o jogo base (`.xci` ou `.nsp`), a **atualização 4.0.0** (`.nsp`) e o `prod.keys` do seu próprio
     console.
4. Abra o `PokeV-Recomp.exe`.
5. Na tela inicial, escolha a pasta com os arquivos do jogo e clique em **Preparar o jogo**.
   A versão do jogo é conferida antes: só Pokémon Violet 4.0.0 e Pokémon Scarlet 4.0.0 são preparados (outras versões e
   arquivos de outros jogos são recusados, com o motivo na tela). No Linux, os arquivos do jogo, saves e configurações
   ficam em
   `~/.local/share/pokev-recomp` (veja [docs/linux.md](docs/linux.md)); o `prod.keys` também é encontrado em `~/.switch`.
6. A primeira configuração recompila o código do jogo no seu PC. Leva de 10 a 30 minutos, conforme o processador, e
   acontece uma vez (de novo só quando uma atualização muda o modo como o código é gerado).
7. Clique em **Jogar**.

---

## Controles

O movimento no teclado fica em **W / A / S / D** e a câmera segue o mouse. Todas as teclas e botões podem ser vistos e
alterados no menu F1.

| Tecla | Ação |
|---|---|
| F1 | Menu de configurações |
| F9 | Grava os passes de renderização do próximo quadro em `build/` (diagnóstico) |
| F10 | Painel de desempenho |
| F11 | Alternar tela cheia |
| F12 | Salvar captura de tela em `screenshots/` |

---

## Contribuidores

Obrigado a todos que relataram problemas e enviaram correções: sem eles esses bugs não teriam sido encontrados.

- **[Atterax](https://github.com/Atterax)**: achou e corrigiu o cabelo roxo / ciano - o tradutor de shaders ignorava o
  código de condição dos desvios, e a iluminação seguia o caminho errado no cabelo ([#4](../../pull/4)); avisou que a
  atualização suportada é a 4.0.0 do jogo, não a 3.0.1 ([#3](../../issues/3)); criou o `LARECOMP_CLOCK` para testes
  repetíveis. Na v0.0.28: sobrancelhas / cílios dos NPCs ([#5](../../pull/5)), zona morta dos analógicos
  ([#6](../../pull/6)), céu com faixas ([#7](../../pull/7)), crash ao entrar numa cidade ([#8](../../pull/8)),
  triângulos esticados na tempestade / neblina ([#9](../../pull/9)), triângulos pretos seguindo NPCs
  ([#10](../../pull/10)), animações da interface a 60 fps ([#11](../../pull/11)), NVIDIA DLAA ([#12](../../pull/12)),
  oclusão ambiente e luz indireta ([#13](../../pull/13)), F1 > Pessoas exibidas ([#15](../../pull/15)) e detalhe de
  pessoas / Pokémon ([#16](../../pull/16)). Na v0.0.29: F1 > Detalhe do mundo e desempenho em detalhe alto
  ([#17](../../pull/17), [#25](../../pull/25)), quadros pretos / transparentes ao iniciar batalhas corrigidos
  ([#26](../../pull/26)), áudio `hwopus` ([#28](../../pull/28)) e melhorias no DLAA ([#29](../../pull/29)). Na v0.1.0:
  reflexos na água e opções no F1 ([#44](../../pull/44)), estabilidade de quadros em sessões longas e DLAA
  ([#45](../../pull/45)), cópias de storage para textos do mapa ([#46](../../pull/46)) e correção do salto do
  Miraidon a 60 fps ([#48](../../pull/48)). Na v0.2.0: depth clamp no chão da Poké Bola ([#57](../../pull/57)),
  otimização de spin de espera do kernel ([#58](../../pull/58)), correções de captura e câmera de Tera Raid a 60 fps
  ([#59](../../pull/59), [#65](../../pull/65)), correção de rostos em pose neutra ([#60](../../pull/60)), câmera interna
  a 60 fps ([#61](../../pull/61)) e correção de linhas pretas no DLAA em chefes de Tera Raid ([#66](../../pull/66)).
- **[didslima](https://github.com/didslima)**: testou o AppImage no Bazzite, relatou que ele usava a pasta de dados do
  Legends: Arceus ([#1](../../issues/1)) e corrigiu: pasta de dados própria do PokeV-Recomp, só arquivos do Pokémon
  Violet aceitos, nomes do PokeV-Recomp no AppImage, com testes ([#2](../../pull/2)). Na v0.0.28: suporte a
  ultrawide 32:9 - câmera Hor+ e HUD, menus e arte da tela de título mantidos em 16:9 ([#14](../../pull/14)). Na
  v0.0.29: identidade independente do `PokeV-Recomp` ([#30](../../pull/30), [#32](../../pull/32), [#34](../../pull/34)),
  substituição resiliente do `lasgame.dll` ([#31](../../pull/31)), diagnósticos de GPU em placas AMD e quadros lentos
  ([#35](../../pull/35), [#36](../../pull/36)), correções no Metal/runtime ([#39](../../pull/39)) e CI multiplataforma
  com 57 execuções de testes automatizados ([#33](../../pull/33), [#37](../../pull/37), [#38](../../pull/38),
  [#40](../../pull/40)).
  Na v0.0.30: contorno do travamento da GPU nos golpes de Água Terastalizados ([#22](../../issues/22)) e tabelas de
  salto com verificação distante no gerador ([#42](../../pull/42)). Na v0.1.0: staging de UBOs em compute de pools
  secundários ([#43](../../pull/43), [#27](../../issues/27)) e integração com o RecompLauncher ([#50](../../pull/50)). Na
  v0.1.1: verificador assíncrono de atualizações e UX das notas de lançamento ([#54](../../pull/54),
  [#62](../../pull/62)), canal de pré-lançamento ([#56](../../pull/56)) e auto-atualizador do AppImage no Linux
  ([#55](../../pull/55)). Na v0.2.0: auto-atualizador ZIP no Windows ([#63](../../pull/63)) e preservação de proporção e
  pillarboxing cinemático em ultrawide ([#67](../../pull/67), [#69](../../pull/69)).

Relatos e pull requests são bem-vindos: veja o [CONTRIBUTING.md](CONTRIBUTING.md).

---

## Créditos e agradecimentos

- **Peiikai**: criador do [LAS Recomp](https://github.com/peiikai/LASRecomp) - o recompilador estático, a arquitetura
  do runtime e o tradutor de shaders Maxwell em que este projeto se baseia.
- **Hexveil404**: criador do [PokeZ-ARecomp](https://github.com/Hexveil404/PokeZ-ARecomp), que trouxe os serviços do
  sistema do Switch e o suporte à engine de Pokémon.
- **fabioschmidt01 & Antigravity**: arquitetura, multi-threading para Intel Xeon, ajustes para a Intel Arc B580,
  integração do Intel XeSS e os ports de Pokémon Violet e Arceus.
- **Projeto Ryujinx**: referência de comportamento para o kernel do Switch e a GPU NVN.
- **[PKG Traduções](https://pkgtraducoes.com.br/)**: o mod de tradução para português do Brasil (distribuído por eles).
- **Bibliotecas open-source**: SDL3, FFmpeg, Dear ImGui, Vulkan Memory Allocator, Shaderc, XeGTAO, LibHac, Intel XeSS SDK.

O código próprio do PokeV-Recomp está sob a [licença MIT](LICENSE); os componentes em `third_party/` mantêm as suas
próprias licenças.

---

## Aviso legal

O *PokeV-Recomp* é um projeto de fãs, de pesquisa e preservação. **Não** é endossado, afiliado nem patrocinado pela
Nintendo, Game Freak, Creatures Inc. ou The Pokémon Company. *Pokémon*, *Pokémon Scarlet* e *Pokémon Violet* são marcas
dos seus respectivos donos. Nenhum código da Nintendo, binário do jogo, textura, modelo ou fonte é distribuído neste
repositório nem nas suas releases.
