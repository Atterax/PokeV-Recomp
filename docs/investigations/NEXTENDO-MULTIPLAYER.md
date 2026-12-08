# Nextendo Multiplayer — Tera Raid Online End-to-End (Pokémon Violet 4.0.0)

Documentação técnica da integração Nextendo Multiplayer no PokeV-Recomp que culminou na **primeira Tera Raid multiplayer online completa de ponta a ponta** entre duas instâncias independentes (criação de sala privada com Link Code, entrada do cliente, início da batalha, batalha sincronizada até o final, conclusão da raid e captura do Pokémon).

> **Escopo validado:** Tera Raid privada via Link Code entre duas instâncias independentes de Pokémon Violet 4.0.0 com duas contas Nextendo distintas, sem alterar `GAMELIB_ID` (`65ac11c64c56a0bb`) nem recompilar `lasgame.so`. O modo offline continua sendo o padrão (`net_enabled = 0`).

---

## 1. Arquitetura da Integração Nextendo

O fluxo online do Pokémon Scarlet & Violet sobre Nextendo atravessa seis camadas do runtime do PokeV-Recomp:

```mermaid
flowchart LR
    G["Jogo (Pokémon Violet 4.0.0)<br/>NPLN gRPC + Gamesync + PIA + nn::ngc"]
    NSD["nsd:u (runtime/services/nsd.c)<br/>Expande '%' -> 'lp1'<br/>Preserva SNI Nintendo sob Nextendo"]
    DNS["sfdnsres (runtime/services/sfdnsres.c)<br/>cmd 2/10 (GetHostByName) + cmd 6/12 (GetAddrInfo)<br/>Redireciona IP para Nextendo"]
    SSL["ssl (runtime/services/ssl.c)<br/>IConnection cmd 22/23 (Option) + 26/27 (ALPN)<br/>Confia na CA Nextendo + verifica SAN"]
    BSD["bsd:u (runtime/services/bsd.c)<br/>TCP não-bloqueante + UDP NAT/PIA"]
    FS["fsp-srv cmd 202 (runtime/services/fs.c)<br/>RomFS sintético em memória para NgWord2<br/>(0100000000000823, GZIP RFC 1952)"]

    G --> NSD --> DNS --> BSD
    G --> SSL --> BSD
    G --> FS
```

Nenhuma verificação TLS é enfraquecida ou desabilitada: a verificação de cadeia e de hostname (SAN) permanece ativa, confiando na CA fornecida pelo `network-config` do Nextendo além das raízes do sistema.

---

## 2. Problemas Encontrados e Causas Raiz

Durante a depuração passo a passo de Tera Raids online sobre Nextendo, cinco bloqueadores sequenciais foram isolados e corrigidos no runtime:

### 2.1 DNS — `sfdnsres cmd 10` (`GetHostByNameRequestWithOptions`) ausente
- **Sintoma:** `unhandled cmd 10` em `sfdnsres`, impedindo a resolução de `nex.nextendo.network` e abortando o fluxo de raid com `ApplicationErrorCode 7`.
- **Causa raiz:** `runtime/services/sfdnsres.c` implementava `GetAddrInfo` (`cmd 6`/`12`), mas não implementava `GetHostByName` (`cmd 2`/`10`).
- **Correção (`runtime/services/sfdnsres.c`):** implementação de `serialize_hostent_ipv4()` e `handle_gethostbyname()` para `cmd 10` (`GetHostByNameRequestWithOptions`, 12 bytes out: `u32 size`, `s32 h_errno`, `s32 errno`) e `cmd 2` (`GetHostByNameRequest`, legado), seguindo o layout `HOS DNSSerializer::ToBuffer<hostent>`.

### 2.2 SSL / TLS / ALPN — Mapeamento incorreto de command IDs em `IConnection`
- **Sintoma:** conexão TCP para `nex.nextendo.network:443` completava (`SO_ERROR=0`), o jogo chamava `IContext cmd 2` + `IConnection cmd 22` e fechava o socket imediatamente com `tx=0 rx=0`, seguido de `ApplicationErrorCode 7`.
- **Causa raiz:** `runtime/services/ssl.c` mapeava erroneamente `cmd 22/23` como `SetNextAlpnProto`/`GetNextAlpnProto`. Pela ABI do Horizon OS / libnx (`ssl.c`), `cmd 22/23` são `SetOption`/`GetOption` (`SslOptionType`), enquanto `SetNextAlpnProto`/`GetNextAlpnProto` (9.0.0+) são `cmd 26/27` (com retorno `{u32 SslAlpnProtoState, u32 len}`).
- **Correção (`runtime/services/ssl.c`):** mapeamento conforme a ABI real do Horizon OS:
  - `cmd 22`: `SetOption(u8 flag, pad[3], u32 SslOptionType)` (`DoNotCloseSocket`, `GetServerCertChain`, `SkipDefaultVerify`, `EnableAlpn`).
  - `cmd 23`: `GetOption(u32 SslOptionType) -> u8 flag` (rejeitando `EnableAlpn`, que é SetOption-only).
  - `cmd 26`: `SetNextAlpnProto(in_buf)` com validação do formato length-prefixed de lista ALPN.
  - `cmd 27`: `GetNextAlpnProto(out_buf) -> {u32 state, u32 len}`.

### 2.3 NSD / SNI — `TLS hostname mismatch` (`2123-0207` / `0x19e7b`)
- **Sintoma:** após corrigir `IConnection cmd 22/23/26/27`, o handshake TLS chegava a `DoHandshake` (`cmd 9`) mas falhava com `hostname mismatch` (`0x19e7b` / `2123-0207`).
- **Causa raiz:** `nsd:u` (`Resolve`) não expandia o placeholder `%` de ambiente do Horizon OS (`v3-%.vp.n.srv.nintendo.net` → `v3-lp1.vp.n.srv.nintendo.net`) e substituía o hostname pelo domínio Nextendo (`nex.nextendo.network`) antes do TLS. Como o `sni-router` do Nextendo roteia pelo SNI original Nintendo e apresenta certificado com SAN `*.srv.nintendo.net`, a verificação de hostname falhava.
- **Correção (`runtime/services/nsd.c`):** adição de `nsd_expand_env()` (`%` → `lp1`) e preservação do FQDN Nintendo expandido quando `nxe_network_active()` está ativo, deixando o redirecionamento de IP exclusivamente para `sfdnsres`.

### 2.4 System Data Archive `NgWord2` (`0100000000000823`) ausente no início da batalha
- **Sintoma:** HOST criava a raid e CLIENT entrava na sala, mas ao iniciar a batalha ambos abortavam com `[fs] OpenDataStorageByDataId 100000000000823 (not available)` → `[kernel] abort on result 0x7d202 (2002-1001)` → `FATAL: svcBreak`.
- **Causa raiz (confirmada via disassembly do `sdk` de Pokémon Violet 4.0.0):**
  - `nn::ngc::ProfanityFilter::Initialize` chama `nn::ngc::detail::ContentsReader::MountContents` (`0x700834e4c8`) passando um buffer estático de `0x2000` bytes (8.192 B).
  - `MountContents` chama `nn::fs::QueryMountSystemDataCacheSize` (`0x7008224580`) e `nn::fs::MountSystemData("NgWord", 0x0100000000000823, ...)`, ambos via `fsp-srv cmd 202` (`OpenDataStorageByDataId`) com `storage_id = 3` (`BuiltInSystem`) e `data_id = 0x0100000000000823`.
  - `RomFsFileSystem::GetRequiredWorkingMemorySize` (`0x70081d7fd8`) lê o cabeçalho RomFS de `0x50` bytes e calcula `align8(dir_hash_size + dir_table_size + file_hash_size + file_table_size)` (mínimo `0x20`), exigindo `<= 0x2000`.
  - `fsp-srv cmd 202` retornava `MAKE_RESULT(2, 1001)` (`2002-1001`), causando `AbortImpl` imediato.

### 2.5 Formato GZIP dos arquivos `ac_*_nx` dentro do `NgWord2`
- **Sintoma:** após o RomFS sintético montar com sucesso (`QueryMountSystemDataCacheSize` e `MountSystemData` aprovados), `CheckProfanityWords` abria e lia o arquivo `ac_*_nx`, mas abortava em `f_700834cb80` (`0x700834ccec`, `abort on result 0x0`).
- **Causa raiz (confirmada em `0x700834cc34`–`0x700834cc60`):** `FileInputStream::Open` descomprime cada arquivo `ac_*_nx` via `nn::util::GetGzipDecompressedSize` + `nn::util::DecompressGzip` (RFC 1952) antes de passá-lo ao `BinaryReader` / `AhoCorasick::Import`.

---

## 3. Implementação do Fallback Sintético `NgWord2` (Clean-Room)

Sem usar nem redistribuir qualquer dado proprietário da Nintendo:

1. **Construtor RomFS plano em memória (`runtime/romfs_build.h`, `runtime/romfs_build.c`):**
   - `romfs_build_flat_mem(const RomfsMemFile *files, int nfiles, uint64_t *out_size, uint64_t *out_cache_size)` reutiliza os mesmos helpers do RomFS (`name_hash`, `bucket_count`, `align4`, `align16`, `put32`, `put64`) e compartilha um único bloco alinhado a 16 bytes para arquivos com `(data, size)` idênticos.
2. **Conteúdo sintético do `NgWord2` (`runtime/services/fs.c`):**
   - `version.dat`: 4 bytes big-endian (`00 00 00 01` → `GetContentVersion() == 1`).
   - 51 arquivos `ac_{common,0..15}_{not_b,b1,b2}_nx`: todos compartilhando um único bloco constante de **24 bytes** em formato GZIP RFC 1952 (`1f 8b 08 00 00 00 00 00 00 ff 63 60 18 f2 00 00 a2 1b da ac c3 00 00 00`, `CRC32 = 0xacda1ba2`, `ISIZE = 195`), que descomprime exatamente para **195 bytes `0x00`** — um autômato `nn::ngc::detail::AhoCorasick` vazio válido (`9 + 52 + 9 + 52 + 4 + 52 + 17 = 195` bytes).
   - **Tamanhos exatos:**
     - Tabelas de metadados / cache de montagem: **`2.616` bytes (`0xa38`)**, bem abaixo do teto `0x2000` (8.192 B).
     - Imagem RomFS total em memória: **`3.164` bytes** (~3,1 KiB).
3. **Precedência e isolamento em `fsp-srv cmd 202` (`runtime/services/fs.c`):**
   - `storage_id = IN(uint8_t, 0)`, `data_id = IN(uint64_t, 8)`.
   - Se `storage_id == 3` (`BuiltInSystem`), prioriza arquivo real fornecido pelo usuário (`systemdata/<id>.bin`, depois `aoc/<id>.bin`).
   - Fallback sintético via `MemStorage` read-only (`IStorage(ngword2)`, inicializado de forma thread-safe uma única vez por `g_ngword2_lock`) **somente** quando `storage_id == 3 && data_id == 0x0100000000000823ULL`.
   - DLC/AOC (`storage_id != 3`) permanece completamente independente; IDs desconhecidos continuam retornando `MAKE_RESULT(2, 1001)`.

---

## 4. Testes Automatizados

Todas as suítes abaixo cobrem a implementação e são executadas em `clang` (`-std=gnu11 -O2 -Wall -Wextra`):

- `tools/test_ngword2_romfs.c`: valida cabeçalho RomFS `0x50`, `data_start=0x200`, tabelas `2.616 B <= 0x2000`, imagem `3.164 B`, `version.dat`, 51 arquivos `ac_*_nx` compartilhando o mesmo offset GZIP de 24 bytes, descompressão real via `zlib` (`inflateInit2(..., 16 + MAX_WBITS)`) resultando em 195 zeros exatos, `MemStorage` (leituras completas, parciais, cruzando/após EOF, clamp de buffer, `on_close`), precedência de `systemdata/0100000000000823.bin`, isolamento de DLC/AOC, rejeição de IDs desconhecidos e estresse concorrente com 16 threads.
- `tools/test_net_services.py` / `tools/test_net_services.c`: valida `sfdnsres cmd 10`/`cmd 2`, `ssl IConnection cmd 22/23/26/27`, `nsd` expansão `%`→`lp1` e preservação de SNI sob Nextendo, além de `bsd`, `acc`, `ldn` e `nifm`.
- `tools/test_save.py`: regressão de FS e saves (`test_save_errors.c`, `test_save_flags.c`, `test_save_romfs_fds.c`).
- `tools/test_bcat.py` e `tools/test_nextendo_bcat.py`: regressão do serviço BCAT.

---

## 5. Procedimento de Configuração e Reprodução (Tera Raid Privada — 2 Instâncias)

### Pré-requisitos
- Duas contas Nextendo distintas autenticadas independentemente pelo Launcher (aba **Online** → **Enable Nextendo Online (BETA)**).
- Diretórios de dados, configurações e logs isolados por instância (nunca compartilhar o mesmo `LARECOMP_DATA_ROOT` entre instâncias simultâneas).
- **Importante:** usar a variável **`LARECOMP_DATA_ROOT`** (e não `LARECOMP_DATA_DIR`) para isolar o diretório de dados/saves.

### Comandos para reproduzir com duas instâncias independentes (Linux)

**Terminal 1 — HOST:**
```bash
LARECOMP_DATA_ROOT=/caminho/isolado/host/data \
LARECOMP_SETTINGS=/caminho/isolado/host/settings.ini \
/caminho/para/PokeV-Recomp
```

**Terminal 2 — CLIENT:**
```bash
LARECOMP_DATA_ROOT=/caminho/isolado/client/data \
LARECOMP_SETTINGS=/caminho/isolado/client/settings.ini \
/caminho/para/PokeV-Recomp
```

### Passo a passo no jogo
1. Em ambas as instâncias, habilitar **Enable Nextendo Online (BETA)** na aba Online do Launcher e concluir o login OAuth2 com contas distintas.
2. Iniciar o jogo nas duas instâncias e conectar ao modo online no Poké Portal.
3. **HOST:** acessar um cristal de **Tera Raid Battle** → escolher **Challenge as a group** → **Set a Link Code** (sessão privada) e informar o código gerado.
4. **CLIENT:** acessar **Poké Portal → Tera Raid Battle → Link Code** e inserir o código do HOST.
5. Quando o CLIENT aparecer na sala, o **HOST** inicia a batalha.
6. Ambos entram na batalha sincronizada, batalham até derrotar o chefe da raid e realizam a captura.

---

## 6. Evidências do Primeiro Teste Completo Bem-Sucedido (2026-12-07)

- **Jogo:** Pokémon Violet 4.0.0 (`01008F6008C5E000`, `lasgame.so` sem alteração, `GAMELIB_ID = 65ac11c64c56a0bb`).
- **Binário testado:** `PokeV-Recomp` (`SHA-256: ce1e1607ec1d7341939e871164726a1ee5f12164cf04ea1634765324442d251a`).
- **Logs preservados:** `/var/tmp/pokev-nextendo-evidence-20261207/{host,client}/lasrecomp-ngword2-gz.log` (além dos logs anteriores dos crashes `lasrecomp.log` e `lasrecomp-ngword2.log`).
- **Observado nos logs de HOST e CLIENT:**
  - Autenticação Nextendo e `npln-reference` ativos (`[nextendo] publish to runtime: ok`, `gRPC roots` 1204 bytes, CA Nextendo confiada no contexto TLS).
  - Resolução DNS redirecionada para Nextendo (`npln-tenant`, `ncs-nat`, `other-nintendo`), tráfego TLS/gRPC estabelecido e sondas UDP NAT (`16 bytes` TX/RX).
  - Montagem do `NgWord2` sintético sem erros:
    - HOST: `[fs] OpenDataStorageByDataId 0100000000000823 (synthetic NgWord2 RomFS, 3164 bytes, cache 2616 bytes)` (2×).
    - CLIENT: `[fs] OpenDataStorageByDataId 0100000000000823 (synthetic NgWord2 RomFS, 3164 bytes, cache 2616 bytes)` (8×) e sessão TCP `other-nintendo` concluída com `sent 13829 bytes, received 8232 bytes`.
  - **0 ocorrências** de `0x7d202 (2002-1001)`, `svcBreak`, `FATAL` ou `[crash]` em ambas as instâncias.
- **Resultado observado manualmente no jogo:**
  - HOST criou Tera Raid privada via Link Code; CLIENT encontrou e entrou na sala; HOST iniciou a batalha; ambos batalharam sincronizados até o final; raid concluída e Pokémon capturado com sucesso.

---

## 7. Limitações Conhecidas

- **Escopo validado:** apenas **Tera Raid privada via Link Code com 2 instâncias locais** em Pokémon Violet 4.0.0 (além de Union Circle com 2 instâncias validado na v0.12.0).
- **Ainda não validado:**
  - Matchmaking público / busca aleatória de Tera Raids (com outros jogadores na rede Nextendo).
  - Sessões com 3 ou 4 jogadores simultâneos.
  - Multiplayer cross-network (**WAN**) entre redes distintas e fallback TURN.
  - **Link Trade**, **Link Battle**, **Surprise Trade** e **Poké Portal News** via Nextendo.
  - **Pokémon Scarlet** multiplayer online.
- **Filtro local de palavras (`NgWord2`):** o fallback sintético usa autômatos Aho-Corasick vazios (sem lista de palavras proprietária); portanto não aplica censura local de palavrões (a checagem de `@` em `ProfanityFilterBase::IsIncludesAtSign` continua ativa). Se o usuário fornecer um `systemdata/0100000000000823.bin` real, ele tem precedência automática.
- **`IConnection cmd 17`:** aparece como `unhandled cmd 17` no log de SSL em algumas conexões auxiliares, sem impedir o fluxo da Tera Raid; permanece como item de acompanhamento futuro.
