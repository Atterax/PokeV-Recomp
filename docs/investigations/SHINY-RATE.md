# Shiny Rate Cheat — investigação técnica

**Status (2026-12-09):** 4ª rodada (seção 3.8) resolveu as questões 1, 2 e 6 da seção 5: o RollCount dos selvagens é
calculado **em Lua** (charm +2, Sparkling Power +nível, surto +0/1/2) e o charm foi medido nas coletas de 2026-12-03.
5ª rodada (3.9): anomalias explicadas, classificação, critérios A–G passam; **implementação na branch
`feature/sv-shiny-rate` (sem commit)**; 6ª rodada (3.10): build e AppImage feitos, **pronto para teste em jogo**; 8ª rodada (3.11): diagnóstico `LARECOMP_SV_SHINY_RATE_LOG`. (Rodadas anteriores: 2ª, análise estática, 3.6; 3ª, instrumentação, 3.7.)

Cada afirmação está marcada com o grau de certeza:
- **[confirmado]**: visto no código gerado, no executável do jogo ou nos logs coletados;
- **[inferido]**: decorre de fatos confirmados, mas não foi observado diretamente;
- **[hipótese]**: ainda não estabelecido.

Jogo analisado: *Pokémon Violet* 4.0.0 (main build ID `709BFD6611529864`). O `.text` de Scarlet 4.0.0 difere do de
Violet só em 2 instruções (`tools/sv_patches.py`; [NEXT-STEPS](../NEXT-STEPS.md)), então os endereços abaixo valem para
os dois jogos **[inferido]**.

## 1. Objetivo da feature

Controlar a chance de Pokémon shiny **apenas em encontros selvagens**:

- **OFF:** o comportamento original do jogo.
- **Níveis:** 1:2048, 1:1024, 1:512, 1:256, … até 1:1.
- **Fora do escopo, sem alteração:** Pokémon com shiny lock (incluindo Koraidon e Miraidon), ovos, Tera Raids,
  encontros fixos e eventos, e Pokémon já gerados.
- **Shiny Charm:** a influência legítima do charm continua valendo, sem ser aplicada duas vezes.

## 2. Ferramentas usadas

- **Análise estática do código gerado** (`generated/main`, a partir do `exefs/main` do jogador) e das relocações do
  executável. Os scripts usados são só de leitura e não fazem parte do repositório.
- **Instrumentação de diagnóstico `LARECOMP_SV_SHINY_TRACE=1`** (`runtime/sv_shiny_trace.c`, com ligação marcada
  `SV shiny trace` em `runtime/fnprof.c`):
  - registra cada chamada do gerador: quem chamou (`lr` + 2 níveis), o número de rolagens e os 0x60 bytes do bloco de
    parâmetros;
  - só lê registradores e memória e escreve só no log; foi testada isoladamente (registradores, bloco e pilha
    idênticos depois do trace);
  - não muda o `GAMELIB_ID`. **É temporária e deve ser removida** depois da investigação.
- **Coleta 1:** uma sessão de cerca de 2 minutos (22:07–22:09 de 2026-12-01), **com o Shiny Charm no inventário** (o
  save gravado pelo jogo durante a sessão tem o item 632; consultado numa cópia com `zaimport --query`). 457 chamadas
  do gerador.

## 3. Findings confirmados

### 3.1 O gerador: `f_7000def2b8`
- **[confirmado]** É a única função do código gerado que, ao mesmo tempo:
  - cria um Xoroshiro128+ (semente `0x82A2B175229D6A5B`);
  - separa valores de 32 bits em metades de 16 e faz XOR entre elas;
  - compara o resultado com 16.

  Entre 72 funções que criam o Xoroshiro, nenhuma outra faz as três coisas.
- **[confirmado]** Na entrada, ela copia um **bloco de parâmetros de 0x60 bytes** apontado por `x1`. Campos
  identificados:

| Offset | Tamanho | Significado | Evidência |
|---|---|---|---|
| `+0x18` | u64 | **modo do PID**: 32 bits baixos = PID fixo, 32 altos = modo | comparado em `0x7000def428` / `0x7000defb04` / `0x7000defe54` |
| `+0x28` | u16 | espécie (número nacional) | nos logs, valores como 187 Hoppip, 179 Mareep, 661 Fletchling **[inferido]** |
| `+0x2e` | u8 | nível; `0xff` = sorteia de 1 a 100 | `0x7000defe20`: `rand(100) + 1` |
| `+0x37` | u8 | **número de rolagens (RollCount)** | contador dos laços em `0x7000def48c` e no laço com semente |

### 3.2 O laço de rolagens usa `xor < 16`
- **[confirmado]** Modo `+0x18 == 0x3_ffffffff` (aleatório com rolagens), sem semente: laço em
  `0x7000def44c`–`0x7000def48c`. Sorteia um PID, calcula `xor` das metades (PID e TID), **para quando `xor < 16`**,
  senão repete até `+0x37` vezes. Com `+0x37 == 0`, o laço é pulado.
- **[confirmado]** O mesmo modo, com semente: laço em `0x7000defcc0` (Xoroshiro semeado), teste `xor <= 15`.
  **É equivalente a `< 16`, não é shiny lock.**
- **[confirmado]** Formato igual ao de `GenerateParam9.RollCount` e `Encounter9RNG.GetAdaptedPID` do PKHeX 24.7.27.
  Isso é uma comparação, não uma prova de que o jogo faz a mesma coisa em todos os casos.

### 3.3 Shiny lock: um modo separado
- **[confirmado]** Modo `+0x18 == 0x1_ffffffff` (`0x7000defb04`):
  - sorteia **um único** PID e **não** usa o laço de rolagens;
  - se `xor < 16`, aplica `pid ^= 0x10000000` (`0x7000defb40`), **forçando o resultado não-shiny**.
- **[inferido]** É o shiny lock (o mesmo que `Shiny.Never` no PKHeX). **Não deve ser modificado.** Mexer só nos laços
  do modo 3 deixa esse caminho intacto.
- **[confirmado, 2ª rodada]** Os outros modos (ver 3.6.1): `0xffff0002_ffffffff` = **shiny forçado**,
  `0xffff0004_ffffffff` = sorteio 50/50 entre o lock (`0x1_…`) e o shiny forçado; qualquer outro valor = PID fixo
  (32 bits baixos).

### 3.4 Os caminhos de chamada
O gerador só tem dois chamadores diretos (`f_7000dec698` e `f_70012615e8`). Nenhuma relocação aponta para ele. Na
coleta 1, todas as chamadas vieram de três caminhos **[confirmado]**:

| Caminho | Cadeia de chamadas | Chamadas | Rolagens | Blocos observados |
|---|---|---|---|---|
| **A1** | `f_7000def2b8` ← `f_7000dec698` ← `f_7000debf7c` ← `f_7001245474` ← **`f_70012451d0`** | **229** | **3** | espécies das áreas iniciais, nível 7–11 |
| A1 | (a mesma) | **35** | **1** | nível 1, algumas com espécie 0 |
| A2 | `f_7000def2b8` ← `f_7000dec698` ← `f_7000debf7c` ← `f_7000debe4c` (19 chamadores) | **31** | 1 | 26 com espécie 0, 5 no nível 10 |
| B | `f_7000def2b8` ← `f_70012615e8` ← `f_7001261458` ← `f_7001261080` (← `f_700157513c` e dezenas de outras) | **162** | 1 | todas com espécie 0, nível 1 |

- **[confirmado]** Todas as 457 chamadas usaram o modo `0x3_ffffffff` (aleatório com rolagens).
- **[confirmado]** **`f_70012451d0` é uma função nativa chamada por scripts Lua.**
  - A única referência a ela no executável é a relocação em `0x700443a538`.
  - Essa relocação fica dentro de uma tabela `luaL_Reg`: pares de nome e função, nomes com hash, entradas `__gc`.
  - O nome registrado é **`f7AC1FE6B`**.
- **[confirmado]** **A A1 recebe o número de rolagens, não o calcula.**
  - `f_70012451d0` pega do Lua um objeto que já tem o bloco preenchido.
  - `f_7001245474` só aloca um objeto de 0x90 bytes e chama `f_7000debf7c`.
  - Nenhuma das duas escreve `+0x37`.
- **[confirmado]** **14 funções escrevem um byte em `+0x37`** junto com campos vizinhos do bloco.
  - Uma delas, `f_700160ffd0`, lê o valor de uma tabela FlatBuffers (escrita em `0x700161253c`).
  - **[inferido]** Nesse caminho as rolagens vêm dos dados do jogo, provavelmente encontros fixos ou raids.

### 3.5 Leitura do item 632 (Shiny Charm)
- **[confirmado]** Há 22 lugares que carregam o número 632 (`0x278`). Destes:
  - 3 analisados são alocação, log ou número de linha, não consultas à mochila;
  - **`f_70006fd1d4`** chama `f_70006bf9f0(632, f_700068a12c())`, só a partir das vtables em `0x70043e6540` e
    `0x70043e7778`.
- **[refutado, 2ª rodada]** `f_70006fd1d4` **não** é a verificação do charm: `f_70006bf9f0(tamanho, alocador)` chama
  `alocador->vtbl[+0x30](tamanho, 4)`, ou seja, é `new` de um objeto de **0x278 bytes** seguido do construtor
  `f_700268a8c4`. As 186 chamadas de `f_70006bf9f0` usam constantes de tamanho (0x30, 0x98, 0x80…). Os outros usos de
  `0x278` vistos (`main_535.c`, `main_506.c`: `x1 = 0x278, x2 = 8`) também são tamanhos de alocação.
- **[aberto]** Onde o jogo consulta o charm continua **desconhecido**. Procurar a constante 632 não basta.

### 3.6 Segunda rodada (2026-12-02, só análise estática)

Feita sobre `generated/main` e o `exefs/main` do build `709BFD66…` (descomprimido só para ler strings e relocações, numa
pasta temporária). **Não houve coleta nova**: o trace `runtime/sv_shiny_trace.c` não existe mais no working tree atual
(nem no worktree `release/next-pr81-pr82`) e precisa ser recriado para a coleta 2.

#### 3.6.1 O gerador (`f_7000def2b8`) em detalhe
- **[confirmado]** O bloco é copiado para `sp+8` (`f_700343c210(sp+8, x1, 0x60)` em `0x7000def37c`); por isso
  `+0x37` aparece como `sp+0x3f` e `+0x18` como `sp+0x20` no código gerado.
- **[confirmado]** `+0x8` (u8) ≠ 0 → usa um Xoroshiro semeado (`f_7000df78bc`), senão o RNG global (vtable `+0x238`).
  `+0x10` = EC (−1 sorteia), `+0x20` = ID32 do treinador (−1 sorteia), lido como u32 no teste de shiny.
- **[confirmado]** Laço sem semente (`0x7000def44c`): rola um PID, **para se `xor < 16`**, senão `i++` e repete enquanto
  `i < RollCount`. **Total de rolagens = RollCount**; com `RollCount == 0` o laço nem roda e o PID fica com o valor do
  campo de modo (`0xffffffff`). Laço semeado (`0x7000defcc0`): idêntico, teste `xor <= 15`.
- **[confirmado]** **O teste de shiny acontece dentro do gerador** (só para escolher o PID). Ele não grava nenhuma flag
  "shiny": o PID final vai para `+0x18` da cópia e o estado shiny é derivado depois de PID e ID.
- **[confirmado]** Modos:

| `+0x18` | Endereço | Comportamento |
|---|---|---|
| `0x3_ffffffff` | `0x7000def428` | aleatório com `RollCount` rolagens |
| `0x1_ffffffff` | `0x7000defb04` | 1 PID; se shiny, `pid ^= 0x10000000` (**lock**) |
| `0xffff0002_ffffffff` | `0x7000defc78` | 1 PID passado por `f_7000df7a30(id, pid)`: se não é shiny, reescreve os 16 bits altos para ficar shiny (**shiny forçado**) |
| `0xffff0004_ffffffff` | `0x7000defe54` | `rand(2)`: 0 → vira modo `0x1_…` (lock), senão modo `0xffff0002_…` (forçado) |
| outro | `0x7000def490` | PID fixo |

#### 3.6.2 O valor padrão do RollCount é 1
- **[confirmado]** Existe um construtor padrão do bloco, sempre inline: `ST64(bloco+0x30, 0x01ff_ffff_ffff_00ff)`,
  `+0x18 = 0x3_ffffffff`, `+0x10 = +0x20 = −1`, `+0x28 = 0x0001_0000_0000_0000`. Logo, **por padrão `+0x37 = 1`,
  modo 3, espécie 0, `+0x2e = 1`**.
- **[confirmado]** Ele aparece em 23 funções (lista no fim da seção). **Em nenhuma delas o `+0x37` é regravado na
  mesma função**: quando muda, é em um chamado (por exemplo `f_700160ffd0`).
- **[confirmado]** `f_70012451d0` (A1) usa esse construtor quando o objeto recebido do Lua é nulo ou de tipo inválido
  (bloco estático em `0x700472e3a8`). **[inferido]** Isso explica as chamadas da A1 com 1 rolagem, espécie 0 e nível 1
  da coleta 1.

#### 3.6.3 `f_700160ffd0`: leitor de dados FlatBuffers
- **[confirmado]** Compara nomes de campos (strings em `.rodata`) e copia cada um para o bloco. Campos, na ordem:
  `setRandSeed`, `setPersonalRand`, `rareType`, `devId`, `formId`, `item`, `level`, `sex`, `seikaku`, `seikakuHosei`,
  `tokuseiIndex`, `tokusei`, **`rareTryCount`**, `talentType`, `effortValue`, `friendship`, `heightType`, `weightType`,
  `scaleType`, `trainerId`, `scaleValue`, IVs/EVs (`hp`, `atk`, `def`, `spAtk`, `spDef`, `agi`, `talentValue`).
- **[confirmado]** `rareType` → modo `+0x18`; **`rareTryCount` → `+0x37`** (escrita em `0x700161253c`).
- **[confirmado]** É o **único** código que lê a string `rareTryCount` (`0x7003aef6d4`). Chamadores: `f_700160df74`,
  `f_7001878778`, `f_7001905ce0` (os três constroem o bloco padrão antes) e uma tail call de `main_619.c`.
- **[inferido]** É o caminho dos Pokémon definidos em dados (encontros fixos, presentes, raids e eventos): o RollCount
  vem do arquivo, não de um cálculo. **[hipótese]** Nenhum encontro selvagem passa por ele.

#### 3.6.4 A tabela Lua da A1
- **[confirmado]** A tabela `luaL_Reg` de `f7AC1FE6B` tem só 4 funções: `fD41E1021` (`0x7001c462b0`), `fB91A909C`
  (`0x7001c46410`), `f0DC6CEFD` (`0x7000ef1b70`, cria um objeto novo via `f_7000ef1d30`) e `f7AC1FE6B`
  (`0x70012451d0`). **Nenhuma grava `+0x37`.** O objeto chega ao Lua como `{u8 tipo; ptr bloco}` (o ponteiro em `+8`
  vai como `x1` até o gerador).
- **[inferido]** Por isso **a análise estática não encontra quem escreve o RollCount 3 da A1**: o bloco é preenchido
  antes de ir para o Lua, provavelmente por uma cópia de 0x60 bytes (`memcpy`) ou por escritas largas. É preciso a
  instrumentação da seção 6.

#### 3.6.5 Outro achado
- **[confirmado]** `f_7000debc24` monta um bloco com espécie `0x3e6` ou `0x3e7` (conforme um flag da versão), nível 70,
  modo 3 e **1 rolagem**, e chama `f_7000debe4c` (A2). **[hipótese]** É o Koraidon/Miraidon (falta checar os devIds):
  se for, o "lock" deles não vem do modo 1 nesse ponto.

Construtores padrão do bloco: `f_7000debc24`, `f_7000e13168`, `f_70012451d0`, `f_70012615e8`, `f_7001315150`,
`f_70013154e4`, `f_700134fb30`, `f_700139cd14`, `f_700154c60c`, `f_700160df74`, `f_700172b12c`, `f_70017e0034`,
`f_7001878778`, `f_7001905ce0`, `f_7001cc0384`, `f_7001cf53cc`, `f_7001ddb050`, `f_7001fe8fa4`, `f_7002036a68`,
`f_70020ef514`, `f_70029d37f0`, `f_70029d3a5c`, `f_70029d3cc8`.

### 3.7 Terceira rodada (2026-12-02, instrumentação dinâmica): ferramenta pronta, coleta pendente

**Ainda não há resultados de jogo.** A coleta A/B depende de alguém jogando: a janela de teste ignora teclado e
controle, e não há gravação de entrada para Scarlet/Violet.

#### 3.7.1 Instrumentação (`LARECOMP_SV_SHINY_TRACE=1`)
- **Arquivos:**
  - `runtime/sv_shiny_trace.c`: o trace;
  - uma linha marcada `SV shiny trace` em `runtime/fnprof.c`;
  - `tools/test_sv_shiny_trace.c`: teste;
  - `tools/sv_shiny_trace.py`: analisador.
  
  Os quatro são **temporários**. **O `GAMELIB_ID` não muda**: nenhum arquivo do gerador, nem `cpu.h`, foi tocado. O
  `lasgame.so` do jogador continua valendo.
- **Entradas de função** (o gancho `FN_ENTER` → `fnprof_hit`, que fica ligado a sessão toda):

| Evento | Função | O que registra |
|---|---|---|
| `GEN` | `f_7000def2b8` | ponteiro `x1`, `+0x37`, `+0x18`, espécie, nível, `+0x8`, os 0x60 bytes, cadeia guest (lr + frames por `x29`) |
| `CTOR` | os 23 construtores de 3.6.2 (inclui `f_70012451d0`, a entrada da A1) | `lr`, `sp`, cadeia guest |
| `A1-OBJ` | `f_7001245474` (só a A1 chama) | o ponteiro do bloco vindo do objeto Lua e seu `+0x37` |
| `FB` | `f_700160ffd0` | bloco, `+0x37` antes, a tabela FlatBuffers |
| `LUANEW` / `LUANEW-OBJ` | `f_7000ef1b70` (native `f0DC6CEFD`), `f_7000ef1e7c` | o objeto criado para o Lua, assim que o ponteiro aparece |

- **Escritas em `+0x37`: watchpoints de hardware** (só Linux): breakpoints de escrita de 1 byte pelo `perf_event_open`,
  com `SIGTRAP` síncrono.
  - Pegam **qualquer** store que toque o byte: `STRB`/`STR`/`STP`/`STUR`, um store largo em `+0x30`, o `memcpy` do
    host (o `memcpy` do jogo é HLE) e cópias parciais.
  - O disparo vem logo depois da instrução, na thread que escreveu.
  - Cada linha `WRITE` registra: valor antigo e novo, o PC do host e o backtrace do host como offsets no
    `lasgame.so`, e os registradores guest `x0`/`x1`/`x8`/`x9`/`lr`/`x29`/`sp`. Cada função guest é um frame no host,
    então o backtrace é a pilha de chamadas guest; o analisador dá nome às funções pelo `.symtab`.
  - Watchpoints armados: os 3 últimos objetos A1/Lua distintos (`A1-OBJ`, `LUANEW-OBJ`) e o último bloco do
    FlatBuffers. Os blocos de pilha das cadeias A2/B **não** são vigiados: tirariam os objetos da A1 dos 4
    registradores de debug.
- **Saída:** `<data root>/logs/sv_shiny_trace.log`. Análise: `python3 tools/sv_shiny_trace.py <log> <lasgame.so>`.

#### 3.7.2 Segurança
- **[confirmado pelo teste]** O trace só lê. Registradores e bloco ficam idênticos depois de cada evento
  (`tools/test_sv_shiny_trace.c`).
- Não há escrita em memória guest, nem mudança de PID, RNG, RollCount ou locks. Mesmo com um bloco vigiado, o jogo só
  sofre a interrupção do `SIGTRAP`; o store em si é executado normalmente.
- **Custo:** cada chamada guest passa por `fnprof_hit`, então o jogo fica mais lento. Cada (re)armação percorre as
  ~150 threads.

#### 3.7.3 Validação
- **Teste unitário (passou, 2026-12-02)**, numa janela guest falsa em `0x70_0000_0000`:
  - o evento `GEN` registra os campos e a cadeia guest corretos;
  - em outra thread, um `STRB`, um store de 64 bits em `+0x30` e um `memcpy` de 0x60 bytes disparam com antigo e
    novo certos (1→3, 3→5, 5→7);
  - um store em `+0x36` não dispara;
  - uma thread criada depois do primeiro armamento passa a ser coberta no armamento seguinte.
- **Build (2026-12-02):** `build/linux/x86_64/game/PokeV-Recomp`, compilado na imagem `tools/linux/Containerfile`.
  - Contém `sv_shiny_trace_hit` e nenhum código do jogo.
  - Todas as bibliotecas resolvem no host.
  - Para compilar, foi preciso um link `python` → `python3` temporário dentro do container: o Makefile chama
    `python` e a imagem não tem esse comando.
- **Ainda não validado no jogo:** a primeira sessão do protocolo (3.7.5) serve para isso.

#### 3.7.4 Limitações
- **Sem ganchos de saída:** `FN_ENTER` só vê entradas. As "saídas" aparecem nos `WRITE` ou na próxima entrada do
  gerador.
- **Só 4 endereços por vez** (registradores de debug do x86). Um objeto da A1 criado e preenchido **antes** de ser
  visto só é pego se o endereço se repetir, ou pelo caminho `LUANEW-OBJ`, se o objeto vier de `f0DC6CEFD`. Se nenhum
  dos dois acontecer, o analisador mostra "no write seen" e será preciso vigiar outra origem.
- Escritas do kernel no bloco (por exemplo, um `read(2)` direto nele) não disparam (`exclude_kernel`).
- Uma thread nova só é coberta a partir do próximo armamento.
- Código guest que roda numa fibra com `Cpu` próprio aparece como `not on the thread's own Cpu` (sem `x1`).
- Os watchpoints são só do Linux. No Windows o trace registra apenas as entradas.

#### 3.7.5 Protocolo da coleta (A sem charm, B com charm)
1. **Backup** da pasta `save/` antes de tudo.
2. **Validação:** rodar uma vez com o trace e entrar no jogo. Conferir:
   - que o jogo funciona;
   - que aparecem linhas `GEN`, `A1-OBJ` e `ARM`;
   - que não há `WATCH-ERR`.
3. **Teste A:** charm **desligado** (opção "Shiny Charm" do launcher; só funciona com a Pokédex de Paldea incompleta).
   - Ficar parado num ponto fixo de uma rota, longe de surtos e sem sanduíche ativo, por 3 minutos, com o trace.
   - Salvar o log como `sv_shiny_trace.A.log`.
4. **Teste B:** restaurar o mesmo save, ligar o charm e repetir no mesmo ponto, na mesma hora do jogo e pelo mesmo
   tempo. Salvar `sv_shiny_trace.B.log`.
5. Restaurar o save original.

#### 3.7.6 Resultados
Pendentes: a coleta ainda não foi feita.

### 3.8 Quarta rodada (2026-12-09): o cálculo do RollCount está em Lua

Fontes: as 14 coletas de 2026-12-03 em `<data root>/logs/sv_shiny_trace*.log` (feitas com a versão do trace que já
tem os eventos `A1-LUA` e `LUA-RC-SET`); o `exefs/main` de Scarlet 4.0.0 descomprimido só para ler relocações; e a
listagem do bundle Lua de eventos/biblioteca (pack `04280`, hash `be21e65463b9a98f`, extraído de `arc/data.trpfs` na
investigação da issue #108). Nomes Lua são hashes (Haxe): estão citados como aparecem.

#### 3.8.1 O setter do `+0x37`
- **[confirmado]** `f_7001c380f0` (`A_RC_SET` do trace) está registrado em Lua como **`f28857118`** (relocação em
  `0x7004439710`, tabela `luaL_Reg` de `0x7004439508` com ~40 setters/getters do bloco). Ele grava **um byte**
  (`ST8`, sem clamp) no offset que vem da tabela de offsets da classe (o trace mostrou `target = bloco+0x37`).
  O getter par é `fB0C23195` (`f_7001c37fd0`, `LD8`). `f82BDE968` (`f_7001c36ef0`) grava 64 bits em **`+0x18`** (modo).
- **[confirmado]** Validação do método: a mesma busca acha `f7AC1FE6B` → `0x70012451d0` em `0x700443a538`, como em 3.4.
- **[confirmado]** `f28857118` aparece em **um único** proto do bundle: `<0.7585>` (linha 130049), registrado como
  `C2B428A63695FD2C7.S988D7D0A4EEF693D`, com 8 parâmetros (`R0` RNG, `R1` espécie, `R2` forma, …, `R6` bônus de
  rolagens, `R7` opções da entrada da tabela de spawn). Ele monta o bloco e chama `c113335A8.f7AC1FE6B` (A1).

#### 3.8.2 A fórmula (proto `<0.7585>`, pcs 123–173)
```
if opções.rarePercentage existe e rand < rarePercentage:   -- pcs 123–142
    bloco.+0x18 = <modo vindo de cC99399C3.fE42BFA53()>     -- e as rolagens NÃO são calculadas
else:
    rc = 1                                                  -- f28857118(1)
    if Bag.count(632) > 0: rc = rc + 2                      -- item 632 = Shiny Charm
    rc = rc + sparkling                                     -- poder de refeição tipo 7 (abaixo)
    rc = rc + R6                                            -- bônus do chamador (surto)
```
- **[confirmado]** As quatro chamadas a `f28857118` produzem exatamente as sequências do trace:
  **charm OFF `1,1,1`** (a do charm é pulada) e **charm ON `1,3,3,3`**.
- **[confirmado]** `sparkling`: o laço dos pcs 20–91 percorre os poderes ativos (`cC1523134`), aceita os tipos
  6, 7, 8, 9 cujo tipo-alvo é "qualquer" (`fCEF3A56A()`) **ou um dos dois tipos da espécie** (`f8E4A0018`/`f8C0CBE41`
  com espécie e forma), e guarda o valor (`fD2EF1BBB`, o nível): tipo 7 → rolagens shiny; 8 e 9 → tamanho (tabelas
  de escala nos pcs 193–235, ou seja Humungo/Teensy); 6 → rolagens de **marca** (pcs 281–292: `1 + tipo6`, `+2` com o
  item 1589, Mark Charm). **[inferido]** tipo 7 = Sparkling Power, tipo 6 = Title Power. Os números internos do enum
  diferem do PKHeX em 1.
- **[confirmado]** Soma **aditiva**; Charm, Sparkling e surto mexem só no número de rolagens, nunca no limite `16`.
- **[confirmado]** Exceção: `rarePercentage` (campo `[15]` da entrada da tabela de spawn) troca o modo e pula as
  rolagens; é dado do jogo, por spawn.

#### 3.8.3 O bônus de surto
- **[confirmado]** Chamadores de `<0.7585>` com essa classe: `<0.7665>` (`F71A61170646F68AF`, bônus `0`),
  `<0.7674>` (`F61D1ABB7697071EB`, chamada direta com nível 10 e bônus `0` no ramo Ditto/Zorua/Zoroark 132/570/571)
  e `<0.7675>` (`F316E31E09886ADC9`, o spawner `fldPoke_` com `bosses`/`minions`, 4 chamadas, bônus = parâmetro 14).
- **[confirmado]** Em `<0.7674>` (pcs 257–271): `bônus = 0`; se existe um surto na posição
  (`R0[28].FDCCDAF4C1D58AECA(pos)`) **e a espécie dele (`[4]`) é a do spawn**, `wildPokeType = 1` e
  `bônus += surto:F827DFEC10D130C79()`; senão `wildPokeType = 0`.
- **[confirmado]** `F827DFEC10D130C79` (`<0.7713>`): `(contador >= 30) + (contador >= 60)`, contador = `self[7]`
  (derrotas no surto, **[inferido]**). Constantes `S31B3A0F0EDE70CE2 = 30`, `S3E0AF6DCA7A3EFD3 = 60`.

#### 3.8.4 Grafo de chamadas (selvagem)
```
<0.7674> spawner da área ──(surto? +0/1/2; wildPokeType)──► <0.7675> fldPoke_ ─┐
<0.7665> (bônus 0) ─────────────────────────────────────────────────────────────┼─► <0.7585> rc = 1 [+2 charm] [+sparkling] [+bônus]
<0.7674> ramo 132/570/571 (nível 10, bônus 0) ──────────────────────────────────┘        │ f28857118 → +0x37
                                                                                          ▼
         Lua c113335A8.f7AC1FE6B = f_70012451d0 → f_7001245474 → f_7000debf7c → f_7000dec698 → f_7000def2b8 (modo 3: laço xor<16)
```
- **[confirmado]** `f7AC1FE6B` tem 38 protos chamadores no bundle (refeições/`MealsDemoEntity`, raid
  `OnNetworkReceiverFunction`, `nushi`/Titãs, `OjamaPoke_`, clube, `<0.7670>`…). **Só `<0.7585>` grava o RollCount**;
  os outros ficam com o padrão 1 (3.6.2) ou mudam o modo. `<0.7670>` recria um Pokémon já gerado (copia IVs e o
  modo/PID de `poke` com `f1F0145C7`/`f82BDE968`) **[inferido: sem nova rolagem]**.

#### 3.8.5 Resultados das coletas (A1, espécie > 0, nível > 1)

| Coleta | Charm | rc=3 | rc=1 | Sequências `LUA-RC-SET` |
|---|---|---|---|---|
| `v3-onSC` | ON | 92 | 3 | 77× `1,3,3,3` |
| `v3-offSC` | OFF | 0 | 89 | 78× `1,1,1` |
| `v2-on` | ON | 122 | 2 | 107× `1,3,3,3` |
| `SEM`/`COM SHINY CHARM`, `probe-*` | OFF/ON | 0 / 29–212 | — | (trace anterior, sem `LUA-RC-SET`) |

- Os logs `*-off.log` com rc=3 têm 2–4 sessões emendadas (`---- start`); separadas, as sessões rc=3 são de charm ligado
  ou misturadas. Nenhum rc > 3 em nenhuma coleta: **surto e Sparkling Power ainda não foram medidos**.
- As poucas chamadas rc=1 com espécie real em sessões ON não foram atribuídas (candidatas: `<0.7670>` ou outro
  chamador da A1).

#### 3.8.6 Probabilidade (`p = 16/65536 = 1/4096` por rolagem, `P = 1 − (1 − p)^rc`)

| Charm | Surto (derrotas) | Sparkling | rc | 1 em |
|---|---|---|---|---|
| não | — | — | 1 | 4096 |
| sim | — | — | 3 | 1365,7 |
| não | ≥30 / ≥60 | — | 2 / 3 | 2048,3 / 1365,7 |
| sim | ≥60 | — | 5 | 819,6 |
| não | ≥60 | 3 | 6 | 683,1 |
| sim | ≥60 | 3 | 8 | 512,4 |

Batem com a literatura de SV (o modelo do PKHeX). Teste determinístico: `python3 tools/test_sv_shiny_model.py`
(temporário, como o trace).

#### 3.8.7 Consequência para a implementação
- O ponto certo para identificar o selvagem **não é o código nativo**, e sim o proto Lua `<0.7585>`: no nativo, a A1
  atende dezenas de criações. Uma forma sem tocar no bytecode: no `f_7001c380f0` (setter), marcar o bloco que recebeu
  RollCount via Lua; no gerador, só agir em blocos marcados e no modo 3. **[hipótese]** precisa de prova de que
  nenhum outro proto chega ao setter (a busca diz que não) e de que `<0.7670>` não rola.
- Isso exige um gancho no `fnprof`/runtime em vez de `sv_patches.py`? A decisão é da implementação; o trace atual já
  observa os dois pontos sem mudar o `GAMELIB_ID`.

### 3.9 Quinta rodada (2026-12-09): anomalias, classificação e a implementação

Sem sessão de jogo nesta rodada: tudo abaixo é análise estática (bundle `04280`, `exefs/main` de Scarlet 4.0.0) ou
releitura das 14 coletas de 2026-12-03. **Surto e Sparkling Power continuam sem medição em jogo.**

#### 3.9.1 As gerações de 1 rolagem "sem explicação"
- Parser novo, `tools/sv_shiny_sessions.py` (branch `feature/sv-shiny-rate`): separa as sessões emendadas, liga cada
  `GEN` da A1 às chamadas `LUA-RC-SET` feitas no mesmo bloco desde a geração anterior e lista as que o setter não tocou.
- **[confirmado]** Sessões das versões antigas do trace (sem `LUA-RC-SET`, ou com `block=0`: as `probe-*-20261204v1`)
  **não dão para correlacionar**; o parser as marca e não conta anomalias nelas. Era a causa das centenas de "anomalias"
  de Hoppip/Fletchling níveis 2–4 numa primeira leitura.
- **[confirmado]** Nas sessões correlacionáveis, **toda** geração com RollCount vindo do setter tem espécie > 0 e
  nível > 1, e o rc = o último valor escrito (`1,1,1` → 1; `1,3,3,3` → 3). As gerações A1 com espécie > 0, nível > 1 e
  **sem** setter são **42**, em 3 grupos:

| Grupo | Nº | Bloco | Origem | Confiança |
|---|---|---|---|---|
| Gimmighoul 999, forma 1 (Roaming), nível 100, **EC fixo 0** | 25 (5 em sessões com charm) | rc 1 padrão, modo 3 | construtores de exibição que gravam nível 100 e chamam a A1 (`<0.26288>` `SCC0EE799D8DF51CC`, `<0.29320>` `S1C2E57C1B903E0B7`; chamados por Pokédex `pokedex_03_*`, ícones `ptn_pokeicon`/`L_poke_icon_`, evolução `AfterPoke_`, busca da caixa `msg_ui_box_search_12`) | **[inferido, alta]** modelo de exibição, não encontro |
| Espécies nível 100 em pares (1007, 147, 334, 398, 440, 741, 753, 822) | 16 | idem, EC −1 | os mesmos construtores (uma tela que monta vários Pokémon seguidos) | **[inferido, alta]** |
| Sudowoodo 185, nível 35 | 1 | o mesmo bloco gerou antes espécie 0/nível 1 | outra entrada Lua no host (`0x7000e6a7d0…`, os selvagens vêm de `0x7001d38030`) | **[não identificado]**, mas **não passou pelo setter** |

  Nenhum grupo é um bloco reescrito depois do setter, nem uma leitura do charm em outro contexto: o setter nunca foi
  chamado neles.

#### 3.9.2 `<0.7670>` não copia o PID
- **[confirmado]** `<0.7670>` recria um Pokémon de um `poke` guardado (IVs com `f1F0145C7`, espécie, forma, nível…) e
  chama a A1, **sem** `f28857118`. O modo vem de `<0.7670.0>`: `poke:fF0CEA3BE() ~= 0` → `cC99399C3.fE42BFA53()`,
  senão `cC99399C3.f71D1609D()`.
- **[confirmado]** `f71D1609D` = `f_7001c39050` → `0x1_ffffffff` (**lock**); `fE42BFA53` = `f_7001c39070` →
  `0xffff0002_ffffffff & 0xffff_ffffffff = 0x2_ffffffff` (**shiny forçado**). Ou seja: o PID é **novo**, mas o
  estado shiny é preservado pelo modo, e o laço de rolagens (modo 3) nunca roda. Não pode virar shiny nem deixar de ser.

#### 3.9.3 `rarePercentage`
- **[confirmado]** É montado por `<0.7712>` (`F5D09FC6236346FD9`), da **mesma classe do surto** (`CEEA840FA8B531E93`,
  dona do bônus `F827DFEC10D130C79`): `self[15] = {rarePercentage, ribbon, scale}`, cada um lido dos dados do surto
  (`has`/`get`, `f47F0CBED`/`f1A12EF1B`). O spawner passa `surto[15]` como opções a `<0.7585>` só quando o surto vale
  para aquele spawn (`<0.7665.0>`/`<0.7674.0>`).
- **[confirmado]** Em `<0.7585>`: `if rand_float(100.0) < rarePercentage: modo = fE42BFA53()` (shiny forçado) e **as
  rolagens não são calculadas** (o setter não é chamado). `LOADF 100.0` decodificado de `Bx = k + B·2 + C·512`.
  É uma **porcentagem por spawn**, independente de charm, surto e Sparkling.
- **[hipótese]** Usado por surtos de evento (dados entregues por BCAT); quais surtos e valores não foi visto.

#### 3.9.4 Classificação

| Encontro | Entrada | Setter `f28857118`? | Modo do gerador | A opção age? |
|---|---|---|---|---|
| Selvagem (spawner da área) | `<0.7674>` → `<0.7675>` → `<0.7585>` | sim | 3 | **sim** |
| Surto em massa (mesma espécie) | idem, bônus `+0/1/2` | sim | 3 | **sim** (rolagens do surto incluídas) |
| Surto com `rarePercentage` sorteado | `<0.7585>` pcs 123–142 | não | 2 (forçado) | não |
| Selvagem `<0.7665>` (bônus 0) | `<0.7665>` → `<0.7585>` | sim | 3 | sim |
| Disfarce Ditto/Zorua/Zoroark | `<0.7674>` pc 83, nível 10 | sim | 3 | sim (é a aparência do selvagem) |
| Pokémon recriado | `<0.7670>` | não | 1 ou 2 | não |
| Fixos/presentes/eventos de dados | FlatBuffers `f_700160ffd0` (`rareTryCount`) | não | do arquivo | não |
| Raid | `<0.15852>` (`Raid`, `OnNetworkReceiverFunction`) → A1 | não | padrão/do dado | não |
| Titã | `<0.16403>` (`nushi_*`) → A1 | não | idem | não |
| Exibição (Pokédex, ícones, caixa, evolução) | `<0.26288>`, `<0.29320>`, … → A1 | não | 3, rc 1 | não |
| Refeição/piquenique | `<0.14855>` (`MealsDemoEntity`) → A1 | não | 3, rc 1 | não |
| Ovo | não encontrado na A1 (caminhos A2/B, 3.4) | não | — | não |

  "Não" na última coluna vale **por construção**: a opção só age num bloco que o setter acabou de escrever. Raids,
  Titãs e ovos foram classificados pelo nome/strings do proto chamador **[inferido]**, mas nenhum deles chama o setter
  (busca exaustiva no bundle: 4 chamadas, todas em `<0.7585>`) **[confirmado]**.

#### 3.9.5 Critérios de implementação

| | Critério | Resultado |
|---|---|---|
| A | Selvagem identificável | **passa**: setter só em `<0.7585>` (estático); todas as 437 gerações com setter nas coletas são selvagens (espécie > 0, nível 2–35) |
| B | Modo do gerador | **passa**: `+0x18` lido na entrada; só `0x3_ffffffff` |
| C | Rolagens originais preservadas | **passa**: a opção multiplica o RollCount do jogo; o byte `+0x37` não é alterado |
| D | Charm/surto/Sparkling entendidos | **passa (estático)**; charm medido; surto e Sparkling não medidos, mas a opção não depende dos valores deles |
| E | `rarePercentage` excluído | **passa**: o setter não é chamado nesse ramo e o modo é 2 |
| F | Recriados intactos | **passa**: `<0.7670>` usa modo 1/2 e não chama o setter |
| G | Ovos/raids/Titãs/roteiro intactos | **passa**: nenhum chama o setter |

#### 3.9.6 Implementação (branch `feature/sv-shiny-rate`, worktree `/var/tmp/pokev-shiny-rate`, sem commit)
- **Semântica:** `sv_shiny_rate = N` (`larecomp.ini`; `LARECOMP_SV_SHINY_RATE` tem prioridade). **1 = jogo original**
  (padrão; também 0/ausente). Até 4096. O gerador faz `RollCount × N` sorteios (no máximo 65535), com o mesmo teste
  `< 16`, o mesmo RNG e o mesmo bloco. Chance por Pokémon selvagem: `1 − (1 − 1/4096)^(rc·N)`. Exemplos: N = 16 →
  1/256,5 sem charm, 1/85,8 com charm; N = 4096 → ~63% sem charm, ~95% com charm (não é garantido; 1:1 não existe).
- **Por que rolagens e não o limite:** o jogo deriva o shiny do PID depois, com `< 16`. Subir o limite pararia o laço
  num PID que o jogo leria como não-shiny.
- **Pontos (`tools/sv_patches.py`, 4.0.0 Scarlet e Violet, cada um confere a palavra original):**
  `0x7001c38164` (`strb` do setter: grava como antes e marca `{bloco, valor}` por thread), `0x7000def2b8` (entrada do
  gerador: a marca vale se `x1` é o bloco, `+0x37` ainda tem o valor e o modo é 3; é consumida sempre),
  `0x7000def480`/`0x7000defcf4` (releitura do RollCount nos laços sem/com semente). Runtime:
  `runtime/hle/sv_shiny_rate.c`.
- **Custo:** muda o `GAMELIB_ID` (`sv_patches.py` entra no hash): **todo jogador recompila o jogo** ao atualizar. Sem
  custo por frame; os dois `f_` tocados perdem o `flagfuse`.
- **Falta:** linha no menu F1/launcher (não há SDL3 nesta máquina para compilar UI); **validação em jogo**.

#### 3.9.7 Testes (2026-12-09)
- `python3 tools/test_sv_shiny_model.py` → passou.
- `zig cc -std=gnu11 -O1 -Iruntime runtime/sv_shiny_trace.c tools/test_sv_shiny_trace.c -lpthread` → passou.
- `cc -std=gnu11 -O1 -UNDEBUG -Iruntime tools/test_sv_shiny_rate.c -lpthread -lm` → passou (uma cópia com um assert
  errado aborta, então os asserts valem).
- `SV_MAIN_IMG=<main descomprimido> CC='zig cc' python3 tools/test_sv_shiny_rate_patches.py` → passou: palavras
  conferidas no `main` de Scarlet 4.0.0; o C gerado pelos 4 pontos compilado contra `runtime/cpu.h` e executado.
- **Não feito:** build completo (sem SDL3), geração completa do `generated/main` com os pontos, jogo.

#### 3.9.8 Validação em jogo pendente (protocolo)
1. Recompilar o jogo com a branch; `sv_shiny_rate` ausente: conferir com o trace que os rc são os da 3.8.5.
2. `LARECOMP_SV_SHINY_RATE=64` com `LARECOMP_SV_SHINY_TRACE=1`: os selvagens devem gastar até `rc·64` sorteios; raids,
   Titãs, Pokédex continuam com 1.
3. Surto: 0/30/60 derrotas, esperado `1,1,2,3`/`1,1,3,4` sem charm (sequências do setter).
4. Sanduíche Sparkling 1–3 de um tipo do alvo: `+1/+2/+3`; de outro tipo: `+0`.

### 3.10 Sexta rodada (2026-12-09): build, verificação dos pontos e pacote — **pronto para teste em jogo**

- **Build:** AppImage x86_64 completo no container `tools/linux/Containerfile` (Ubuntu 22.04, clang 21). Para rodar
  aqui foi preciso, sem mudar o repositório: `--security-opt label=disable` (o SELinux do Bazzite nega executar
  arquivos `user_tmp_t` de `/var/tmp` no container) e um `python` → `python3` no `PATH` (o Makefile chama `python`).
  Dependências copiadas de `/var/tmp/pokev-rc2/build/linux` (mesmas versões em `build_deps.sh`).
- **Artefato:** `build/dist/PokeV-Recomp-v0.7.0-linux-x86_64.AppImage`, 112 929 272 bytes, SHA-256
  `6426e3f80159e6e4f24df1e0112b3bc6738bced20802e02b836a3fc6e4686feb`, exige GLIBC 2.35. Abre a tela inicial (pasta de
  dados isolada, 25 s, sem erro).
- **Gerador empacotado** (`lasgen`) rodado no `main` de Scarlet 4.0.0: "16 game patch(es)" (12 + os 4 novos), 101 s.
  O C dos 4 pontos foi conferido no código gerado: rótulos e destinos dos desvios iguais, `subs32`/`COND_CC` do laço
  intactos, `sp` igual (`sub sp, #0xf0` vira o mesmo `c->sp -= 0xf0`), só `x8` muda nas releituras (como o `ldrb`
  original). As duas funções com ponto perdem o `regpromote`/`flagfuse` (todo `f_` com ponto perde: comportamento do
  gerador), equivalente e mais lento só nelas. `main_400.c` e `main_714.c` gerados compilam; os `rt_sv_shiny_*` estão
  exportados no executável (`nm -D`), como o `rt_sv_slot_duration` existente.
- **Violet:** **não verificado de forma independente** (não há dump de Violet nesta máquina). A base é só o diff
  binário registrado em `tools/sv_patches.py` (`.text` difere em 2 `mov` em `0x700149b9c8`/`0x700149b9d4`, longe
  dos pontos). Cada ponto confere a palavra original na geração: num Violet diferente, o gerador **falha com assert** em
  vez de gerar código errado.
- **Defeito corrigido:** `LARECOMP_SV_SHINY_RATE` inválido (`abc`, `64x`) forçava 1 e ignorava o ini; agora é ignorado
  (vale o ini). Números são limitados a 1..4096.
- **Testes novos** em `tools/test_sv_shiny_rate.c`: setter repetido (`1,3,3,3`), valor que baixou depois do setter,
  dois blocos marcados em seguida, reuso de endereço após uma geração não relacionada, geração em modo de lock consome a
  marca, 255 × 4096 → 65535, 4 threads × 20 000 gerações intercaladas, rate 1 igual ao jogo para rc 0..255, parsing do
  ambiente. Com `LARECOMP_SV_SHINY_RATE=64`/`=1` no ambiente o teste antigo falhava (o ambiente vence o ini, como
  deve); agora ele limpa a variável no início.
- **Marca obsoleta (análise):** a marca é por thread e consumida pela **próxima** entrada do gerador naquela thread,
  qualquer que seja. Ela só seria aplicada errado se: o setter rodasse, o Lua não chegasse à A1 (erro no meio de
  `<0.7585>`), e a próxima geração da thread fosse de um bloco **no mesmo endereço**, com o **mesmo** `+0x37` e modo 3.
  Possível em teoria (reuso de memória do Lua), sem caso visto; o efeito seria um Pokémon não selvagem com mais
  sorteios. Registrado como risco residual.
- **Custo:** ganchos ~0,6 ns por geração não selvagem e ~1–2 ns por selvagem (micro-benchmark no host). O custo real
  com rate alto é o dos sorteios a mais: cada sorteio no jogo é uma chamada virtual ao RNG recompilado (não medido;
  estimativa 20–50 ns), então rate 64 ≈ +2–10 µs por spawn e o pior caso (65 535 sorteios) ≈ 1–3 ms por spawn; com
  rate alto o laço quase sempre para cedo (no shiny).
- **RNG:** o laço sem semente usa o RNG **global** do jogo (objeto em `0x70046d90c8`, vtable `+0x238`). Com rate > 1,
  cada sorteio a mais avança esse RNG: os eventos aleatórios seguintes (natureza/IVs do mesmo Pokémon, outros spawns)
  recebem outros números. A distribuição não muda, mas a sequência não é a do jogo original (manipulação de RNG e
  reprodutibilidade de seeds deixam de valer). Com rate 1 é idêntica. O laço com semente usa um Xoroshiro local.

#### 3.10.1 Protocolo de teste em jogo (para quem jogar)
1. Backup de `save/`. Rodar o AppImage acima; ele recompila o jogo (o `GAMELIB_ID` mudou).
2. **A (padrão):** sem variável, com `LARECOMP_SV_SHINY_TRACE=1`, 3 min parado numa rota. `python3
   tools/sv_shiny_sessions.py <log>` deve mostrar as sequências `1,1,1` (sem charm) ou `1,3,3,3` (com) e rc = 1/3.
3. **B:** `LARECOMP_SV_SHINY_RATE=64`, mesmo lugar. O trace mostra o `rc` do bloco (inalterado: 1/3); a mudança está nos
   sorteios — esperar bem mais shinies (≈1/64 sem charm, ≈1/22 com). Raids, Titãs, Pokédex: inalterados.
4. **C:** sem variável, `sv_shiny_rate = 64` no `larecomp.ini`: igual a B. `LARECOMP_SV_SHINY_RATE=abc`: vale o ini.
   `=0`/`-5`: jogo original. `=99999`: 4096.
5. Surto 30/60 e sanduíche Sparkling: protocolo da 3.9.8.

#### 3.10.2 Correção da 3.10.1 (7ª rodada, 2026-12-09)
- **O AppImage da 3.10 não contém o trace.** `runtime/sv_shiny_trace.c` e a linha `SV shiny trace` do
  `runtime/fnprof.c` só existem (não versionados) no working tree principal; a branch `feature/sv-shiny-rate` não os
  tem e o executável não tem símbolos `sv_shiny_trace`. Os passos 2–4 da 3.10.1 com `LARECOMP_SV_SHINY_TRACE=1` não
  funcionam nesse build; sem o trace, só a frequência de shinies é observável.
- Mesmo com o trace, o `GEN` registra o `rc` do bloco na entrada (o valor do jogo), não o limite multiplicado, nem os
  sorteios usados, nem o resultado shiny. Nada mostra que a multiplicação aconteceu nem o limite de 65535.
- **Proposta (não implementada):** uma linha de log só no runtime (`runtime/hle/sv_shiny_rate.c`, sem mexer nos pontos
  nem no `GAMELIB_ID`, então sem recompilar o jogo): para cada geração marcada, `rc` do bloco, modo, rate, limite
  efetivo e quantas releituras do laço houve. Releituras < limite ⇒ o laço parou num shiny (cada releitura é um
  sorteio não shiny). Ligada por variável de ambiente, desligada por padrão.
- O teste em jogo deve usar uma **pasta de dados separada** (`LARECOMP_DATA_ROOT`): o build compila o jogo na pasta de
  dados com outro `GAMELIB_ID`, e a versão normal teria de recompilar de novo (10–30 min) ao voltar.

### 3.11 Oitava rodada (2026-12-09): diagnóstico `LARECOMP_SV_SHINY_RATE_LOG` — build instrumentado para teste em jogo

**Nenhuma validação em jogo feita.** Só runtime (`runtime/hle/sv_shiny_rate.c`): pontos, algoritmo e `GAMELIB_ID`
(`dbb68d483b084306`, igual ao da 3.10) inalterados, então quem já compilou o jogo com o build da 3.10 não recompila.

#### 3.11.1 O que registra
`LARECOMP_SV_SHINY_RATE_LOG=1` (exatamente `1`; desligado por padrão, lido uma vez por processo): uma linha por geração
de um bloco **marcado pelo setter** (selvagem), em stderr, que o jogo grava em `<pasta de dados>/lasrecomp.log`:
```
[sv-shiny-rate] gen=1 thread=1 block=772fa460e0 rc=3 mode=3ffffffff rate=64 bound=192 reloads=192 draws=192 result=exhausted applied=yes
[sv-shiny-rate] gen=2 thread=1 block=772fa460e0 rc=3 mode=3ffffffff rate=64 bound=192 reloads=56 draws=57 result=shiny-test-passed applied=yes
```
(saída real do driver de teste, não do jogo)

| Campo | Significado |
|---|---|
| `gen` | número da linha no processo |
| `thread` | id próprio da thread (1, 2, … na ordem em que cada uma registra), não o tid do sistema |
| `block` | endereço do bloco de 0x60 bytes |
| `rc` | `+0x37` lido na entrada do gerador = o RollCount do jogo (charm/surto/Sparkling já somados) |
| `mode` | `+0x18`: `3ffffffff` = aleatório com rolagens |
| `rate` | N configurado (ambiente ou ini, já limitado a 1..4096) |
| `bound` | limite efetivo do laço: `rc × N` (máx. 65535); `rc` se excluído; 0 fora do modo 3 |
| `reloads` | quantas vezes o laço releu o limite (o ponto `0x7000def480`/`0x7000defcf4`) |
| `draws` | sorteios **do laço** (o PID único dos outros modos não conta) |
| `result` | `exhausted` (`reloads == bound`: todos falharam no `< 16`), `shiny-test-passed` (`reloads < bound`: o sorteio `reloads + 1` passou no `< 16` do próprio laço), `no-loop` (`bound == 0`) |
| `applied` | `yes`, `no-mode` (modo ≠ 3) ou `no-rc-changed` (`+0x37` mudou depois do setter) |

- **Por que a contagem é exata:** no laço gerado (3.10), um sorteio que passa no `< 16` sai **antes** da releitura;
  um que falha relê o limite, incrementa e volta enquanto `i < limite`. O limite não muda durante uma geração (mesmo
  byte da pilha, mesmo rate). O registro abre na entrada do gerador e fecha na próxima entrada do gerador ou chamada
  do setter na mesma thread; um laço roda inteiro entre os dois.
- **`shiny-test-passed` é o teste do laço** (ID que o gerador leu em `sp+0x28`), o mesmo que o jogo usa. **[hipótese]**
  O Pokémon aparece shiny; confirmar no jogo é parte do teste.
- **Impressão atrasada:** a linha sai na próxima chamada do gerador/setter da thread; a última geração antes de fechar
  o jogo pode não aparecer.
- **Sem linha** = geração não marcada: raids, Titãs, Pokédex/caixa, ovos, recriados (`<0.7670>`), `rarePercentage`
  (o setter não é chamado nesses caminhos). Uma linha `applied=no-mode` **não deveria aparecer** (o setter só roda
  antes de gerações modo 3): se aparecer, é uma descoberta.
- **Custo e segurança:** desligado, um `if` por geração marcada; ligado, uma linha por spawn selvagem (alguns por
  segundo). Não chama o RNG, não escreve na memória do jogo, não muda `t_rate`, o limite nem a marca (os testes
  comparam o total de sorteios com o log ligado e desligado).

#### 3.11.2 Procedimento em jogo
**Preparação (uma vez):** pasta de dados separada (o build compila o jogo nela; a versão normal não precisa recompilar
ao voltar):
```
mkdir -p ~/pokev-shiny-test
cp -a --reflink=auto ~/.local/share/pokev-recomp/games ~/.local/share/pokev-recomp/save ~/pokev-shiny-test/
APP=/var/tmp/pokev-shiny-rate/build/dist/PokeV-Recomp-v0.7.0-linux-x86_64.AppImage
```
Primeira abertura: configurar os arquivos do jogo na tela inicial; o jogo é compilado (10–30 min). O rate é lido ao
abrir: **mudar N exige reiniciar o AppImage, não recompilar**.

1. **N = 1 (jogo original):**
   `LARECOMP_DATA_ROOT=~/pokev-shiny-test LARECOMP_SV_SHINY_RATE=1 LARECOMP_SV_SHINY_RATE_LOG=1 "$APP"`
   Andar 3–5 min numa rota, sem surto nem sanduíche. Esperado: `rate=1 bound=rc` com `rc=1` (sem charm) ou `rc=3`
   (com), `applied=yes`.
2. **N = 64:** igual com `LARECOMP_SV_SHINY_RATE=64`, mesmo lugar. Esperado: `rate=64 bound=64` (sem charm) / `192`
   (com); quase todas `exhausted`, algumas `shiny-test-passed` (≈1/64,5 ou ≈1/21,8 das linhas).
3. **Ini:** sem `LARECOMP_SV_SHINY_RATE`, com `sv_shiny_rate = 64` em `~/pokev-shiny-test/larecomp.ini` (editar com o
   jogo fechado): `rate=64`. Com `LARECOMP_SV_SHINY_RATE=abc`: `rate=64`. Com `=1`: `rate=1`. Com `=99999`: `rate=4096`.
4. **Surto / Sparkling:** o `rc` das linhas da espécie do surto deve ser `1, 2, 3` (0/30/60 derrotas, sem charm);
   Sparkling 1–3 de um tipo do alvo: `rc` +1/+2/+3; `bound = rc × N`.
5. **Análise:**
   `grep '\[sv-shiny-rate\]' ~/pokev-shiny-test/lasrecomp.log | grep -o 'rc=[0-9]* .*applied=[a-z-]*' | sort | uniq -c`
   Falha: `bound ≠ rc × N` (até 65535); `draws > bound`; `reloads > bound`; linha com `applied=no-mode`; linhas de
   raid/Titã/Pokédex; um `shiny-test-passed` cujo Pokémon não aparece shiny (anotar hora e espécie).

### 3.12 Porte para v0.14.0 (2026-12-09)

Ramo `feature/sv-shiny-rate-v0.14` (worktree `/var/tmp/pokev-shiny-v014`), a partir da tag `v0.14.0`
(`03fc1af`). O ramo anterior saía de v0.7.0 + 12 commits de perfmon (`193e110`), 176 commits atrás.

- **Portado:** `runtime/hle/sv_shiny_rate.c`, a chave `sv_shiny_rate` do ini, os 4 pontos em `tools/sv_patches.py`
  (que agora tem 22 entradas: 18 da v0.14.0 + 4) e os testes. Nenhum ponto coincide com os da v0.14.0 (fps, Lua,
  evolução por troca). Os testes de contagem da v0.14.0 (`test_sv_trade_evo.py`, `test_scarlet_support.py`) passaram
  de 18 para 22.
- **ID do código do jogo:** muda (`9157b4d2cd316ba6` → `7694176d0c9c3f24` com as opções do release) porque
  `tools/sv_patches.py` faz parte dele: inevitável. O ID base (`d8f91b6e6f1aace7`) é o mesmo.
- **zaimport:** o erro "save editor helper (zaimport) is missing" vinha do **empacotamento** do build anterior
  (`tools/linux/package.sh`, que não inclui `zaimport`), não da base nem do caminho: o runtime procura
  `<pasta do executável>/zaimport/zaimport`, e só `tools/za/dist-linux.sh` (o script do release e da CI) o publica
  (`dotnet publish`, .NET 8). O build da v0.14.0 usa `dist-linux.sh`, e `zaimport` está dentro do AppImage.
- **Shiny Charm:** com `zaimport` presente, o cheat (item 632 no save) deve funcionar, mas **não foi testado em
  jogo**. O teste sintético `rc=3 → bound=192` só valida o multiplicador, não o bônus do charm no jogo.

Comandos (pasta de dados separada; a primeira abertura recompila o jogo):
```
APP=/var/tmp/pokev-shiny-v014/build/dist/PokeV-Recomp-v0.14.0-linux-x86_64.AppImage
LARECOMP_DATA_ROOT=~/pokev-shiny-test14 LARECOMP_SV_SHINY_RATE=1 LARECOMP_SV_SHINY_RATE_LOG=1 "$APP"
LARECOMP_DATA_ROOT=~/pokev-shiny-test14 LARECOMP_SV_SHINY_RATE=64 LARECOMP_SV_SHINY_RATE_LOG=1 "$APP"
```

### 3.13 Higher Shiny Rate na interface (2026-12-10, branch `feature/sv-higher-shiny-rate`, base `8887d54`)
- **Nome e lugar:** "Higher Shiny Rate", na aba Cheats do launcher, categoria **Shiny Cheats**. É uma configuração do `larecomp.ini`, não uma edição do save.
- **Só selvagens:** apenas os 4 pontos desta seção (setter, entrada do gerador, dois reloads). O ponto com seed das raids (`0x7000defd04`) **não** faz parte desta branch.
- **Configuração:**
  - `sv_higher_shiny_rate` (0/1, padrão 0) liga e desliga;
  - `sv_shiny_rate` é o multiplicador usado quando ligado (padrão 64: 64 rolagens sem o Shiny Charm, 192 com ele; de 1 a 4096).
- **Precedência:**
  1. `LARECOMP_SV_SHINY_RATE=<n>` (diagnóstico) vence sempre, inclusive com o toggle desligado. É lida uma vez por processo; um valor vazio ou inválido é ignorado. O launcher nunca a define.
  2. Sem ela, o toggle decide: desligado → 1 (o jogo original); ligado → `sv_shiny_rate`.
- **Quando vale:** o valor é lido a cada geração selvagem. Mas o launcher só existe antes do jogo começar, então mudar o toggle exige voltar ao launcher (reiniciar o jogo). Não há entrada no menu F1.
- **Diagnóstico:** `LARECOMP_SV_SHINY_RATE_LOG=1` imprime `rc` (o RollCount do jogo: 1 + charm + Sparkling + surto), `rate` e `bound = rc × rate` por geração selvagem.

### 3.14 Tera Raid Shiny Cheat (2026-12-10, mesma branch; `runtime/hle/sv_tera_raid_shiny.c`)

Opção `sv_tera_raid_shiny` (launcher: Cheats > Shiny Cheats, desligada por padrão, `larecomp.ini`). Só raids normais de Paldea, offline.

**Por que não mais rolagens.** O PKHeX regenera o Pokémon de raid a partir da seed (`EncounterTera9.cs:220`, `rollCount = 1`; `Encounter9RNG.IsMatch`). Um PID de outra rolagem, ou reescrito, é ilegal. Controle negativo: em 1307 de 1307 casos, o PID da toca reescrito para shiny dá `LEGAL = False`.

**Método.** Antes da geração, troca-se a seed do spec por outra seed do mesmo encontro cujo primeiro PID é shiny. O Pokémon inteiro sai do gerador do jogo com essa seed, e nada é editado depois.

**Evidências (Violet 4.0.0, idênticas no Scarlet):**
- **Seed.** O binding Lua `f_7001878410` lê os argumentos 2 a 9. O construtor `f_7001878778` grava a seed só em `0x70018788a8` (`str x26, [sp, #0x10]`, spec+0), logo depois de `strb w8, [sp, #0x18]` (seeded = 1).
  - Já vêm preenchidos por `SetupInitialSpec` (`0x7001878814`): espécie, forma e nível, em spec+0x28/+0x2a/+0x2e.
  - Depois, `f_7000debe4c` (gerador) recebe o spec, e `f_700160e108` recebe `w3` = argumento 8 do Lua (falso no cristal, proto 2895 pc 322).
  - `f_700160e108` só lê spec+0x10, e só com `w3` = 1 (`0x700160f754`/`0x700160fa14`). Logo, nessa chamada a seed só serve ao gerador.
  - O script do cristal passa a seed apenas para `fB227A435` (pc 313–324).
- **Flags.** Registro do bloco `0xCAAC8800`: +0x18 vale 0 (normal), 1 (preta) ou ≥ 2 (evento) (RaidCrawler `Raid.cs`).
  - O endereço do bloco é capturado na carga (`0x7002a0852c`, `x22`) e na escrita (`0x70014cd9ec`). Nos logs I1/I1b é o mesmo endereço dentro de cada sessão.
  - Na geração, o bloco é lido; exige-se exatamente um registro com a seed, `enabled` = 1, flags = 0 e área de 1 a 22. Kitakami e Blueberry ficam em outros blocos e nunca casam.
- **Progresso da história.** A linha não é lida nem presumida.
  - Exige-se que o sorteio de estrelas da substituta dê as mesmas estrelas que o da toca em **todas** as 5 linhas de `raid_difficulty_lottery`, tanto com `<=` quanto com `<`.
  - Assim as estrelas são as mesmas qualquer que seja a linha do jogador.
  - A tabela de estrelas vem do nível que o jogo pôs no spec (12/20/35/45/75: um nível por tabela, verificado). A espécie, a forma e o nível do spec precisam ser a entrada que a própria seed da toca sorteia.
- **Busca.** A seed é de 32 bits; a primeira saída é seed + 0x229D6A5B.
  - Os 7 bits baixos `v` fixam o Tera (`v & 31 < 18`) e, com `v < 100`, o sorteio de estrelas.
  - Percorrem-se só as faixas de 2²⁵ seeds com `v` compatível, a partir de um ponto fixado pela seed da toca, então a mesma toca dá sempre a mesma substituta.
  - Cada candidata é verificada por inteiro: estrelas em todas as linhas, mesma entrada para a versão, mesmo Tera e shiny (EC, ID falso e PID).
- **Tabelas.** `cache/sv_raid_tables.txt` é gerado do jogo do próprio jogador por `zaprompts --raid-tables` (`tools/za/sv_raid_tables.py`).
  - Os totais por estrela são conferidos com o PKHeX (5800/5300/7400/8800 ou 8700/9100/6500), e as linhas somam 100.
  - Sem o arquivo, ou com ele rejeitado, a seed original é mantida.

**Exclusões:**

| Caso | Motivo da exclusão |
|---|---|
| Opção desligada | a seed é a do jogo, sem nem log |
| `net_enabled` | nenhuma sessão online |
| Raid preta ou de evento | flags ≠ 0 |
| Seed fora do bloco de Paldea | não é toca de Paldea |
| Seed em mais de um registro | ambígua |
| Gema "Default" | 6 entradas de 5★ |
| Toca já shiny | mantida |
| Sem substituta | ~2% das tocas nas simulações |
| Parceiros NPC | construtor `f_7001905ce0`, modo lock; nenhum patch |
| Selvagens, ovos, fixos | não passam por este construtor |

Também não há patch em `0x7000defd04`.

**Validação:**
- `tools/test_sv_tera_raid_shiny.c` (com `SV_RAID_TABLES_TXT`): as 6 seeds registradas, os 3 substitutos da P2.4, 400 tocas aleatórias × 5 tabelas nos dois jogos, as exclusões e o OFF (100000 chamadas devolvem a seed).
- `tools/test_sv_tera_raid_shiny_patches.py` (com `SV_MAIN_IMG`): as palavras de instrução e o contexto; com OFF, 200000 stores idênticos ao `str` original, sem tocar outros bytes.
- `tools/pkhex_tera_shiny_check` (PKHeX `cd20cbed`): **1307/1307 substitutas LEGAL**, todas com o mesmo template da toca, shiny, mesmo Tera, EC = sub + 0x229D6A5B e `GetOriginalSeed` = sub (1★ a 5★, Scarlet e Violet). Os 1307 controles com PID reescrito são ilegais.

**Não comprovado:**
- **Recompensas.** O cristal chama `FE77BCB620AB2EDCA(1, pk.f0BD5134F(), estrelas, pk.f64B2F13C(), dropTableFix, dropTableRandom, r1)` (pc 332–344) sem a seed; o sorteio das recompensas não foi localizado. Se depender do Pokémon gerado ou da seed do spec, as recompensas podem mudar.
- **Tera exibido.** Se o Tera do Pokémon final vier do cristal (`fB762BF0A`, pc 326) ou do gerador, não importa: é igual por construção.
- ~~**Captura.**~~ Resolvido no gameplay abaixo: os capturados são os Pokémon das seeds substitutas.

**Gameplay (2026-12-10, Violet, offline, AppImage `bff24008`; log `gameplay-20261210-224432.log`).**
- T1 (toggle e persistência), T2 (OFF) e T3 (ON) foram aprovados pelo jogador.
- Três substituições aparecem no log. Os três Pokémon foram achados numa **cópia** do save (`main`, SHA-256 `15ae33c3…`), procurando o EC = seed + 0x229D6A5B (`tools/pkhex_tera_shiny_check save`):

| Toca → substituta | Onde | Espécie | Tera | EC / PID | IVs, natureza, habilidade | PKHeX |
|---|---|---|---|---|---|---|
| `45a09c5d` → `499abc54` | caixa 31, slot 11 | 610 Axew, 3★ | Dragon | `6c3826af` / `2b1c8eb9` | 8/31/13/10/26/31, Rash, #2 | LEGAL, origin seed `499ABC54` |
| `b6b6ed4a` → `b83bccca` | party 6 | 624 Pawniard, 2★ | Rock | `dad93725` / `88832d26` | 25/23/31/9/16/20, Docile, #2 | LEGAL, origin seed `B83BCCCA` |
| `1e4f5558` → `491105cf` | party 5 | 550 Basculin, 3★ | Water | `6bae702a` / `a8200d85` | 31/30/2/31/4/0, Relaxed, #2 | LEGAL, origin seed `491105CF` |

- Os três são shiny (xor 1).
- Comparação com o PKHeX gerando a partir da substituta: EC, IVs, natureza, habilidade, gênero, escala, Tera e template são idênticos.
- O PID difere só nos 16 bits altos (`2b1c`/`6ab0`, `8883`/`c92f`, `a820`/`e98c`). É o `ForceShinyState` do jogo para o ID do capturador; o gerador de referência usa outro treinador, TID 12345/SID 54321. Os 16 bits baixos são iguais.

**Exclusões ainda não testadas em gameplay:** raids pretas e de evento (nenhuma disponível), Kitakami e Blueberry, sessão online. Hoje as evidências são o código (flags +0x18 ≠ 0, seed ausente ou ambígua no bloco de Paldea, `net_enabled`) e os testes `test_sv_tera_raid_shiny.c` (`test_block`, `test_glue`).

## 4. Hipóteses

- **[hipótese]** **A1 com 3 rolagens = encontros selvagens.** Indícios: espécies e níveis típicos de selvagens, e o
  volume de chamadas compatível com o mundo gerando Pokémon. **A A1 também recebe chamadas de 1 rolagem de origem
  desconhecida**, então a A1 sozinha **não** identifica um encontro selvagem.
- **[hipótese]** **As 3 rolagens = 1 + 2 do Shiny Charm.** Os valores batem com a literatura (cerca de 1/1365), mas
  **toda a coleta 1 foi feita com o charm**. Falta comparar com uma sessão sem ele.
- **[hipótese]** O caminho B cria Pokémon de modelo ou exibição (espécie 0, nível 1, chamado por dezenas de funções de
  interface).
- **[hipótese]** A2 (`f_7000debe4c`, 19 chamadores) atende criações genéricas: presentes, trocas, times de
  treinadores, possivelmente ovos.

## 5. Questões em aberto

1. ~~**Quem escreve `+0x37` no objeto da A1** com valor 3.~~ Respondido em 3.8.1: o setter Lua `f28857118`. (As chamadas de 1 rolagem já têm explicação provável:
   3.6.2.)
2. ~~**A relação exata entre o Shiny Charm e o número de rolagens**~~ (+2, 3.8.2): comparar com uma sessão sem o charm, no mesmo lugar.
3. **Quais caminhos e modos atendem** ovos, Tera Raids, encontros fixos/Titãs, eventos e Koraidon/Miraidon. Em
   especial, se algum deles também passa pela A1 com o modo 3.
4. ~~O que os modos `0xffff0002…` / `0xffff0004…` fazem.~~ Respondido em 3.6.1.
6. ~~**Onde o jogo consulta o Shiny Charm.**~~ Em Lua, `Bag.count(632)` no proto `<0.7585>` (3.8.2). `f_70006fd1d4` foi descartado (3.5).
7. **Medir surto e Sparkling Power** (coletas com 30/60 derrotas e com um sanduíche de Sparkling 1–3).
8. **Ovos, raids e Titãs**: qual modo e RollCount usam (os protos da 3.8.4 dizem por onde passam, falta lê-los).
5. Se algum encontro roda dentro de uma fibra (o trace não registra essas chamadas e mostraria a mensagem "not on the
   thread's own Cpu").

## 6. Próximos passos da investigação

1. **Coleta 2 (sem o charm):** desligar o charm pelo launcher, voltar ao mesmo lugar e andar 1–2 minutos com
   `LARECOMP_SV_SHINY_TRACE=1`.
2. **Coletas 3+:** um cenário por sessão (raid, ovo, encontro fixo, Koraidon/Miraidon), anotando a hora de cada um.
3. **Se for autorizado**, ampliar o trace (só leitura, sem mudar o `GAMELIB_ID`, pelo mesmo gancho em `fnprof.c`):
   - na entrada do gerador: o ponteiro `x1` do bloco, além do que já registra;
   - em `f_700343c210`/`memcpy` quando o tamanho é `0x60` e o `+0x18` da origem é um dos modos: origem, destino, `lr`
     e o `+0x37` (é o candidato principal para a escrita do 3);
   - nas 23 funções da lista em 3.6 e em `f_700160ffd0`: `lr`, ponteiro e `+0x37` na saída;
   - na entrada de `f_70012451d0`: o ponteiro recebido do Lua, para cruzar com os anteriores.
   Com isso, a coleta 2 (sem charm) e uma nova coleta com charm respondem às questões 1 e 2 juntas.

## 7. Direção de implementação (proposta, não implementada)

- **Preservar as rolagens nativas** (`+0x37`), inclusive as do charm. **Se for viável**, aumentar a **chance por
  rolagem** (o limite de `xor`) nos laços do modo 3, em vez de substituir o RollCount.
  - Assim o charm continua agindo como no jogo, e OFF (limite 16) é exatamente o original.
  - A chance efetiva fica `1 − (1 − k/4096)^rolagens`, limitada a 1:1.
- **Aplicar só quando** o chamador e o bloco identificarem com segurança um encontro selvagem: o caminho A1 mais o
  critério que a questão 1 vai fornecer. **Nunca** no modo de lock `0x1_ffffffff`.
- **Mecanismo:** um ponto novo em `tools/sv_patches.py` (versão 4.0.0, conferida pelo build ID), chamando o runtime
  para ler o nível escolhido nas configurações, com uma variável de ambiente para desligar.
- **Custo:** muda o `GAMELIB_ID`, então **todos os jogadores recompilam o jogo** (10–30 min). Isso precisa ser
  anunciado no release.
- **Testes:**
  - determinísticos para a conta: todos os níveis, o limite 1:1, rolagens com e sem charm, e OFF igual ao original;
  - em jogo para cada tipo de encontro da seção 1.
  - Testes estatísticos não bastam como prova.
