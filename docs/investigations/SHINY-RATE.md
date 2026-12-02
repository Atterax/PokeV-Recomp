# Shiny Rate Cheat — investigação técnica

**Status (2026-12-01):** em investigação. **Nada foi implementado.** O cheat só será implementado quando as questões em
aberto da seção 5 estiverem respondidas.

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
- **[confirmado]** Existem outros modos (`0xffff0002…`, `0xffff0004…`, a partir de `0x7000defe54`). **Ainda não foram
  decodificados.**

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
- **[hipótese]** `f_70006fd1d4` é a verificação do charm. Não há prova.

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

1. **Quem escreve `+0x37` no objeto da A1**, e com qual valor para os selvagens e para as chamadas de 1 rolagem.
2. **A relação exata entre o Shiny Charm e o número de rolagens**: comparar com uma sessão sem o charm, no mesmo lugar.
3. **Quais caminhos e modos atendem** ovos, Tera Raids, encontros fixos/Titãs, eventos e Koraidon/Miraidon. Em
   especial, se algum deles também passa pela A1 com o modo 3.
4. **O que os modos `0xffff0002…` / `0xffff0004…` fazem.**
5. Se algum encontro roda dentro de uma fibra (o trace não registra essas chamadas e mostraria a mensagem "not on the
   thread's own Cpu").

## 6. Próximos passos da investigação

1. **Coleta 2 (sem o charm):** desligar o charm pelo launcher, voltar ao mesmo lugar e andar 1–2 minutos com
   `LARECOMP_SV_SHINY_TRACE=1`.
2. **Coletas 3+:** um cenário por sessão (raid, ovo, encontro fixo, Koraidon/Miraidon), anotando a hora de cada um.
3. **Se for autorizado**, ampliar o trace para registrar as 14 funções que escrevem `+0x37`.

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
