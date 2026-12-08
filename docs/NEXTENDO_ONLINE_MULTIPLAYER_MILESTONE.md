# Marco Técnico: Multiplayer Online Nextendo em Pokémon Violet 4.0.0 (PokeV-Recomp)

**Data do marco:** 2026-12-05  
**Título validado:** Pokémon Violet **4.0.0** (`01008F6008C5E000`, Build ID `709BFD6611529864`)  
**Escopo:** Registro histórico e técnico da arquitetura de rede, dos obstáculos enfrentados na engenharia reversa e da primeira validação multiplayer online real entre duas instâncias independentes do PokeV-Recomp via Nextendo.

> **Nota sobre rigor e escopo:** Este documento separa explicitamente fatos confirmados em execução, fatos confirmados por análise estática do código recompilado, e itens ainda não validados. Nenhuma credencial, token, chave privada, UID pessoal ou IP residencial é incluída.

---

## 1. O problema original

Quando o trabalho de rede foi iniciado, o PokeV-Recomp conseguia executar Pokémon Violet 4.0.0 offline, mas **não possuía a infraestrutura de sistema necessária** para que o jogo utilizasse qualquer serviço online. Chamadas a serviços de rede do sistema Horizon retornavam stubs genéricos, dados zerados ou falhas imediatas, impedindo até mesmo a saída do modo offline no Poké Portal.

Habilitar multiplayer online em um título recompilado estaticamente do Nintendo Switch não equivale a "abrir uma conexão HTTP/HTTPS" ou acoplar uma API de matchmaking externa. O executável original de Pokémon Violet (`main`, `sdk`, `subsdk0`) espera um conjunto encadeado de contratos do sistema operacional **Horizon OS** e das bibliotecas proprietárias **NPLN** e **PIA**:

1. **Identidade e credenciais do sistema (`acc:u0` + BAAS):** O jogo exige um fluxo assíncrono de obtenção e cache de `id_token` associado à conta de rede, além da consulta de licença de serviço de rede. Sem isso, o jogo interrompe o fluxo antes mesmo de tentar resolver DNS ou abrir sockets.
2. **Gerenciamento de interface e relógio (`nifm:*`, `ntc`, `nsd:*`):** Antes de trafegar pacotes, o jogo requisita ativação de rede, consulta a configuração IPv4 local (endereço, máscara, gateway, DNS) e garante disponibilidade de relógio de rede.
3. **Resolução DNS e transporte BSD (`sfdnsres`, `bsd:u/s`, `bsdcfg`):** O jogo resolve múltiplos domínios Nintendo (`*.t.npln.srv.nintendo.net`, `nncs1/nncs2-*.n.n.srv.nintendo.net`, `*.p.srv.nintendo.net`) e realiza I/O não-bloqueante TCP/UDP usando a ABI FreeBSD/Switch (`errno`, flags `fcntl`, `poll`, `recvmmsg`, `eventfd`).
4. **TLS, HTTP/2 e gRPC próprios do jogo:** Diferente de clientes que delegam todo TLS ao sistema, análise estática de Violet 4.0.0 confirmou que `main` embute sua própria pilha **OpenSSL + gRPC C-core** sobre sockets `bsd:u`, validando certificados raiz via `GRPC_DEFAULT_SSL_ROOTS_FILE_PATH` e roteando serviços por SNI original e ALPN `h2`.
5. **Signaling, sessões, NAT e transporte P2P (`NPLN` + `Gamesync` + `NNCS` + `PIA`):** Criar ou ingressar em um Union Circle envolve autenticação gRPC (`Auth/IssueToken`), consultas de documento/sessão, probes NAT UDP (`NNCS`), alocação de configuração ICE/STUN/TURN (`AllocateIceServerSet`) e estabelecimento de transporte UDP P2P com protocolo binário **PIA**.
6. **Serviços auxiliares acoplados ao fluxo do menu (`bcat:*`, `am` Web/ErrorViewer, `ldn:u`):** A entrada no Poké Portal dispara sincronização de cache de entrega (`BCAT`) e pode acionar applets de sistema (`ErrorViewer`, `Web`) ou, no modo offline, o serviço de comunicação local (`ldn:u`).

---

## 2. Arquitetura implementada

A infraestrutura foi construída de forma opt-in (**offline continua sendo o padrão** quando a rede está desabilitada) e sem alterar o `GAMELIB_ID` (`65ac11c64c56a0bb`) do código recompilado do jogo. Nem todos os módulos abaixo têm o mesmo papel no teste final: alguns são essenciais no caminho crítico online, enquanto outros existem para isolamento, compatibilidade de fluxo ou diagnóstico.

### 2.1 Diagrama de arquitetura e fluxo de conexão

```mermaid
flowchart TD
    subgraph Launcher["Launcher (processo único: runtime/ui/launcher.mm + nextendo_auth.c)"]
        OAuth["OAuth2 Authorization Code + PKCE (S256)"]
        Loopback["Callback Loopback 127.0.0.1"]
        NexAPI["POST /api/nex-token + GET /api/developers/network-config"]
        OAuth --> Loopback --> NexAPI
    end

    subgraph Handoff["Handoff em Memória (sem gravar tokens em disco)"]
        IdStore["nextendo_id_token.c (PID + nex_token + expiração)"]
        ExpProfile["nextendo_experiment.c (perfil npln-reference: JWT RS256 efêmero RSA-2048)"]
        Roots["nextendo_grpc_roots.c (CA do network-config -> data:/pokev_nextendo/grpc_roots.pem)"]
    end

    NexAPI -- "publish to runtime: ok" --> IdStore
    NexAPI -- "CA PEM + server_host + nat_host" --> Roots
    IdStore --> ExpProfile

    subgraph HorizonHLE["Serviços HLE do Horizon OS (runtime/services/)"]
        ACC["acc:u0 (Ensure/LoadIdTokenCache + AccountId + LicenseKind)"]
        NIFM["nifm:u/s/a (Request + GetCurrentIpConfigInfo cmd 15)"]
        NTC["ntc + nsd:u/a (relógio UTC host + ambiente)"]
        DNS["sfdnsres + net_common.c (redirecionamento seletivo de domínios Nintendo)"]
        BSD["bsd:u / bsd:s / bsdcfg (sockets TCP/UDP, ABI FreeBSD/Switch)"]
        SSL["ssl (HLE nn::ssl com CA/SNI/ALPN)"]
        BCAT["bcat:u/s/a/m (cache local verificado por manifesto + MD5)"]
        AM["am.c (ErrorViewer + Web Applet 0x13 ResultTerminated)"]
        LDN["ldn:u (suporte mínimo offline; não usado no fluxo online)"]
    end

    ExpProfile --> ACC
    Roots -- "hook getenv(GRPC_DEFAULT_SSL_ROOTS_FILE_PATH)" --> GameTLS

    subgraph Guest["Pokémon Violet 4.0.0 (código recompilado: main + sdk + subsdk0)"]
        GameAuth["NsaIdTokenRetriever + Auth/IssueToken"]
        GameTLS["OpenSSL + gRPC C-core embutidos (HTTP/2 + TLS)"]
        GameServices["NPLN: Auth, Gamesync, GameSessionService, Matchmaker, Ugcstore"]
        GamePIA["NNCS NAT Probe + ICE/TURN Config + PIA UDP P2P (0x32ab9864)"]
    end

    ACC --> GameAuth
    NIFM --> GameAuth
    NTC --> GameAuth
    GameAuth --> GameTLS
    GameTLS --> DNS
    GameTLS --> BSD
    GameTLS --> GameServices
    GameServices --> GamePIA
    GamePIA --> BSD
    BCAT -. "sincronização local no menu online" .-> Guest

    subgraph External["Rede / Peers"]
        Nextendo["Nextendo (nex.nextendo.network / nat.nextendo.network)"]
        Peer["Segunda Instância PokeV-Recomp (UDP P2P direto na LAN)"]
    end

    BSD -- "TLS/HTTP2/gRPC + NNCS UDP" --> Nextendo
    BSD -- "PIA UDP bidirecional (0x32ab9864)" --> Peer
```

### 2.2 Componentes implementados e suas responsabilidades

#### A. Autenticação do launcher e handoff em memória
- **OAuth2 Authorization Code + PKCE (`runtime/services/nextendo_auth.c`, `runtime/ui/launcher.mm`):** Implementa o fluxo público PKCE (S256) com escopos `identity friends presence game.matchmaking` e validação de `state`. Credenciais permanecem apenas na memória do processo e são limpas com `nextendo_auth_secure_clear()`.
- **Callback loopback e `nex_token`:** Escuta em `127.0.0.1`, troca o código em `/api/oauth/token`, obtém o token de jogo `nx2.*` via `POST /api/nex-token` (com rotação/renovação quando restam `< 1 h`) e consulta `GET /api/developers/network-config` (`server_host`, `nat_host`, `ca_pem`).
- **Publicação da sessão no runtime (`runtime/services/nextendo_id_token.c`):** Como o launcher e o jogo executam no mesmo processo (`launcher_run` → `boot` em `runtime/main.c`), a sessão é publicada em memória via `nextendo_id_token_set_identity()` sem expor tokens em arquivos, variáveis de ambiente ou endpoints locais. Os tokens OAuth (`access_token`/`refresh_token`) nunca são repassados ao jogo.

#### B. Conta e credenciais de jogo (`acc:u0` e BAAS JWT)
- **`acc:u0` (`runtime/services/acc.c`):** Implementa `IManagerForApplication` (`EnsureIdTokenCacheAsync`, `LoadIdTokenCache`, `GetNetworkServiceAccountId`, `LoadNetworkServiceLicenseKindAsync`) e seus objetos assíncronos (`IAsyncContext`, `IAsyncNetworkServiceLicenseKindContext`). Mantém comportamento *fail-closed* (`ACC_ERR_NO_TOKEN` / `0xca7c`) quando o perfil experimental não está ativo ou quando não há sessão publicada.
- **BAAS e JWT RS256 com chave efêmera (`runtime/services/nextendo_experiment.c`):** Sob o perfil opt-in `LARECOMP_NEXTENDO_EXPERIMENT=npln-reference`, gera em memória uma chave **RSA-2048 efêmera por processo** (`EVP_PKEY_RSA`) e assina o `id_token` em RS256 (validade de 3 horas) contendo o `nex_token` recebido do servidor na claim `nnex` e a versão do título (`tv: "4.0.0"`).

#### C. Serviços de configuração de rede, DNS e relógio
- **`nifm:u`, `nifm:s`, `nifm:a` (`runtime/services/nifm.c`):** Implementam `IGeneralService`, `IRequest`, `IScanRequest` e **`GetCurrentIpConfigInfo` (cmd 15)**, retornando os 22 bytes esperados (`IpAddressSetting` 13 B + `DnsSetting` 9 B) populados a partir da configuração IPv4 real do host.
- **`nsd:u`, `nsd:a`, `ntc` e `sfdnsres` (`runtime/services/nsd.c`, `runtime/services/ntc.c`, `runtime/services/sfdnsres.c`, `runtime/services/net_common.c`):**
  - `sfdnsres` traduz `GetAddrInfo` e aplica o redirecionamento seletivo de domínios Nintendo configurados (`*.t.npln.srv.nintendo.net` e `nncs1-*` → `nex.nextendo.network`; `nncs2-*` → `nat.nextendo.network`; `*.p.srv.nintendo.net` → `nex.nextendo.network`), preservando IPs literais e domínios externos.
  - `nsd:u`/`nsd:a` fornecem informações de ambiente e configuração de rede.
  - `ntc` (`IEnsureNetworkClockAvailabilityService`) fornece disponibilidade de relógio usando o relógio UTC do host no perfil `npln-reference`.

#### D. Transporte, TLS, gRPC e protocolos do jogo
- **`bsd:u`, `bsd:s`, `bsdcfg` (`runtime/services/bsd.c`):** Reimplementam a camada de sockets TCP/UDP com tradução da ABI Switch/FreeBSD (`errno`, `fcntl` `O_NONBLOCK`, `connect` não-bloqueante, `poll`, `recvmmsg`, `eventfd`, leituras de capacidade zero). É a camada efetivamente usada por todo o tráfego NPLN, Gamesync, NNCS e PIA.
- **SSL e integração TLS (`runtime/services/ssl.c`, `runtime/services/tls_peek.c`, `runtime/services/nextendo_grpc_roots.c`):**
  - `ssl` implementa o serviço HLE `nn::ssl` (CA, SNI, ALPN `h2`) com OpenSSL.
  - Porém, para **Pokémon Violet 4.0.0**, a investigação confirmou que o tráfego NPLN/Gamesync usa a pilha OpenSSL/gRPC embutida no próprio `main` sobre `bsd:u`. Para que essa pilha confie na CA retornada pelo `network-config`, `nextendo_grpc_roots.c` materializa o certificado em uma camada RomFS isolada (`cache/nextendo_grpc/romfs/pokev_nextendo/grpc_roots.pem`) e intercepta `getenv("GRPC_DEFAULT_SSL_ROOTS_FILE_PATH")` para apontar para `data:/pokev_nextendo/grpc_roots.pem`.
- **Gamesync, sessões, signaling e NPLN (código do jogo sobre o runtime):** Análise estática mapeou os **7 serviços gRPC / 81 métodos `/nn.npln.*`** em `main`: `auth.v1.Auth` (8), `gamesync.v1.Gamesync` (11), `matchmaking.v1.GameSessionService` (16), `matchmaking.v1.Matchmaker` (4), `ugcstore.v1.Ugcstore` (9), `timber.v1.CompetitionService` (29) e `timber.v1.TradeBoxService` (4). Esses fluxos (tokens, sessões, tickets, alias e signaling) executam nativamente no código recompilado do jogo sobre `bsd:u` + TLS/HTTP2.
- **PIA e comunicação UDP P2P:** O código PIA do jogo realiza probes NAT via NNCS (datagramas UDP de 16 bytes) e estabelece comunicação peer-to-peer UDP usando datagramas com assinatura/magic **`0x32ab9864`**.
- **ICE Server Configuration e STUN/TURN:** O jogo obtém a configuração de servidores ICE/TURN por meio da cadeia `AllocateIceServerSet` (`f_700051f5e4`) → `nn::pia::npln::IceServerConfigGetter` → `TurnJob::WaitServerConfig` / `TurnJob::StepResolveServerAddress`, recebendo e validando o servidor TURN UDP na porta `3489`.

#### E. Serviços de isolamento e compatibilidade periférica (não são o transporte multiplayer)
- **BCAT local offline (`runtime/services/bcat.c`, `docs/BCAT_LOCAL_CACHE.md`):** Implementa `bcat:u/s/a/m` com leitura estritamente local verificada por manifesto (`bcat_manifest.txt`), tamanho e MD5, além de defesa contra *path traversal* e symlinks. Não realiza downloads remotos; desbloqueia o estágio de sincronização do Poké Portal de forma controlada e isolada quando um cache local válido é fornecido via `LARECOMP_BCAT_DIR` ou `bcat/<title_id>`.
- **Applets (`runtime/services/am.c`):** Tratamento de `ErrorViewer` (`0xe`, com decodificação diagnóstica de `Result` em `+0x10` e `ErrorCode` em `+8/+0xc`) e de `LibraryAppletId::Web` (`0x13`).
- **LDN mínimo (`runtime/services/ldn.c`):** Implementa `ldn:u` apenas para evitar `SIGSEGV` quando o usuário tenta abrir funcionalidades locais no modo offline. **Não participa** do multiplayer online Nextendo.

---

## 3. Principais obstáculos e soluções (cronologia técnica)

### 1. Ausência de serviços do sistema necessários pelo jogo
- **Sintoma:** Tentativas iniciais de entrar online falhavam imediatamente ou travavam em stubs genéricos, sem DNS, sockets ou handshakes TLS.
- **Causa identificada:** Faltavam implementações HLE compatíveis com a ABI do Horizon para `nifm`, `bsd`, `sfdnsres`, `nsd`, `ntc`, `ssl`, `acc` e `bcat`, além de divergências de ABI no Linux (`errno`, `O_NONBLOCK`, `recvmmsg`, `eventfd`, re-inicialização de fibers em `runtime/hle/fiber.c`).
- **Evidência disponível:** Logs de runtime e registros históricos em [`docs/investigations/NEXTENDO_IMPLEMENTATION_PLAN.md`](investigations/NEXTENDO_IMPLEMENTATION_PLAN.md) e [`docs/investigations/NEXTENDO_SESSION_FINDINGS.md`](investigations/NEXTENDO_SESSION_FINDINGS.md).
- **Solução implementada:** Implementação modular de `net_common.c`, `nifm.c`, `bsd.c`, `sfdnsres.c`, `nsd.c`, `ntc.c`, `ssl.c`, `tls_peek.c`, `nextendo_grpc_roots.c`, `bcat.c` e hook de fiber, com suíte de regressão em [`tools/test_net_services.c`](../tools/test_net_services.c) e [`tools/test_bcat.c`](../tools/test_bcat.c).
- **Resultado da validação:** `python3 tools/test_net_services.py` e `python3 tools/test_bcat.py` aprovados; runtime passou a estabelecer TCP/TLS, DNS e probes UDP de forma estável.

### 2. Falhas de autenticação e publicação da sessão Nextendo
- **Sintoma:** (a) Inicialmente, o jogo parava em `acc:IManagerForApplication::EnsureIdTokenCacheAsync` com `0xca7c` (`2124-0101`) e abria o ErrorViewer sem gerar tráfego de rede; (b) em uma execução posterior (2026-12-05), clicar em *Conectar* no Poké Portal não surtia efeito algum e o jogo permanecia offline silenciosamente.
- **Causa identificada:** (a) O contrato BAAS `id_token` de Scarlet/Violet não estava estabelecido e `acc:u0` operava *fail-closed* sem receber a sessão do launcher; (b) na regressão de 2026-12-05, clicar em *Play* enquanto o launcher ainda estava em `fetching-profile` abortava `/api/developers/network-config`, resultando em `[nextendo] publish to runtime: failed` e fazendo `acc:u0` retornar `0xca7c`.
- **Evidência disponível:** [`docs/investigations/NEXTENDO_BAAS_AUTH_BLOCKER.md`](investigations/NEXTENDO_BAAS_AUTH_BLOCKER.md) e logs de execução comparando `fetching-profile` vs `ready`.
- **Solução implementada:** Handoff em memória `nextendo_auth.c` → `nextendo_id_token.c`, perfil opt-in `npln-reference` em `nextendo_experiment.c` (JWT RS256 com chave RSA-2048 efêmera + claim `nnex` + `tv: "4.0.0"` + licença `Subscribed` em `acc.c`), e disciplina operacional de aguardar `launcher status ready` antes de iniciar o jogo.
- **Resultado da validação:** `[nextendo] publish to runtime: ok` consistente e conclusão de `Auth/IssueToken` com status `OK` (confirmado na captura `capture8` documentada em `NEXTENDO_SESSION_FINDINGS.md`).

### 3. NIFM `GetCurrentIpConfigInfo` (cmd 15) retornando zeros (`0.0.0.0` e erro `0x10407`)
- **Sintoma:** A camada de rede/PIA recebia endereço IP local `0.0.0.0` e apresentava falhas/erros `0x10407` ao tentar configurar endereçamento local.
- **Causa identificada:** `nifm:IGeneralService cmd 15` (`GetCurrentIpConfigInfo`) não estava implementado e devolvia buffer zerado (`NEXTENDO_SESSION_FINDINGS.md`, linha 63).
- **Evidência disponível:** Logs de `[nifm] IGeneralService cmd 15` e inspeção do contrato binário de 22 bytes (`IpAddressSetting` 13 B + `DnsSetting` 9 B).
- **Solução implementada:** Implementação de `case 15` em [`runtime/services/nifm.c`](../runtime/services/nifm.c) lendo IPv4, máscara, gateway e DNS reais do host e serializando os 22 bytes esperados, com teste unitário `test_nifm_get_current_ip_config_info` em `tools/test_net_services.c`.
- **Resultado da validação:** Logs reais de HOST e CLIENT passaram a registrar `[nifm] GetCurrentIpConfigInfo: ok (22 bytes, dns2=0)`, permitindo a descoberta correta do endereço LAN local nas tentativas P2P.

### 4. Web Applet (`LibraryAppletId::Web` `0x13`) e tratamento de `GetResult` / `PopOutData`
- **Sintoma:** Fluxos que acionavam o Web Applet podiam levar `nn::web::common::CommonApi::JoinAndFinishLibraryApplet` (`sdk 0x700817e004`) a abortar (`AbortImpl`).
- **Causa identificada:** Quando `GetResult` (cmd 30) retornava `0` (sucesso) sem haver um navegador embutido no PC, o SDK do jogo exigia um `WebPageReturnValue` de `0x2000` bytes via `PopOutData` (cmd 101) e abortava ao receber `AM_NO_DATA`.
- **Evidência disponível:** Análise do SDK recompilado de Violet 4.0.0 e comentários/implementação em [`runtime/services/am.c`](../runtime/services/am.c) (`case 30` / `case 101`).
- **Solução implementada:** Para `LibraryAppletId::Web (0x13)`, `GetResult` passou a retornar o código de término/cancelamento do Horizon, fazendo `JoinAndFinishLibraryApplet` pular `PopOutData` e `nn::web::ShowWebPage` retornar `nn::web::ResultTerminated (0x2d2)` de forma limpa, sem fabricar saída de navegador. Coberto por `test_web_applet_terminated` em `tools/test_net_services.c`.
- **Resultado da validação:** Teste unitário aprovado e eliminação de aborts relacionados ao Web Applet sem afetar o `ErrorViewer` (`0xe`).

### 5. Crash (`SIGSEGV`) no fluxo offline por ausência de `ldn:u`
- **Sintoma:** Ao tentar abrir o Union Circle em modo offline (Local Wireless), o jogo sofria `SIGSEGV` em `lasgame.so+0x3b45b3f` (`f_70082f9d40+0x15f`, `nn::ldn::Initialize()`).
- **Causa identificada:** O stub genérico retornava `ResultSuccess (0)` com `nobjects=0` em `ldn:u cmd 0` (`CreateUserLocalCommunicationService`), deixando o ponteiro `IUserLocalCommunicationService*` nulo.
- **Evidência disponível:** Inspeção do SDK recompilado de Violet 4.0.0 (`sdk_096.c`), que também revelou o mapeamento exato de comandos CMIF dessa versão (`cmd 0 = GetState`, `cmd 100 = AttachStateChangeEvent`, `cmd 400 = Initialize`, `cmd 401 = Finalize`, `cmd 402 = Initialize2`), além de `main_167.c:16097` verificando `0x40CB` em `cmd 1`.
- **Solução implementada:** Novo serviço mínimo [`runtime/services/ldn.c`](../runtime/services/ldn.c) com `KEvent` estático fixo, retornando `LDN_RESULT_DISABLED (0x2CCB)` para operações wireless não suportadas e `LDN_RESULT_BAD_STATE (0x40CB)` para comandos fora de estado, mais 13 cenários em `test_ldn_u_service` (`tools/test_net_services.c`, aprovado também sob UBSan).
- **Resultado da validação:** Validado em runtime (`ldn_u_exp`): `cmd 0`, `cmd 402`, `cmd 100` e `cmd 200 -> 0x2ccb` tratados de forma limpa pelo `ErrorViewer`, sem crash. Funcionalidades de rede local wireless permanecem como trabalho futuro independente.

### 6. Investigação do fluxo PIA, signaling, BCAT e criação de sessões
- **Sintoma:** Inicialmente, o fluxo online parava em um congelamento de BCAT e depois em `ErrorViewer` (`0x27a`); posteriormente, ao avançar para a criação de Union Circle, observou-se um pacote UDP de 252 bytes enviado pelo jogo seguido de dezenas de milhares de chamadas `RecvFrom` sem resposta.
- **Causa identificada:**
  - O congelamento inicial vinha de um stub BCAT que não retornava `IDeliveryCacheProgressService` com status terminal `9` (`Done`).
  - A investigação gRPC (`capture3` a `capture9`) confirmou que `Auth/IssueToken` e `ugcstore.GetDocument` completavam com status `OK` antes do BCAT.
  - A implementação de `bcat.c` (cache local verificado por manifesto) desbloqueou o menu online.
  - A captura UDP (`ice_udp_exp`) comprovou que o pacote de 252 bytes **não era STUN/TURN**, mas sim um datagrama **PIA** (magic `0x32ab9864`) enviado durante o estado de espera do host sozinho no Union Circle, enquanto os códigos `0x2c09`, `0x2c0a` e `0x10408` observados em `pia.result_err` correspondiam a polling transitório não-bloqueante (`WouldBlock`/fila vazia/assíncrono pendente).
- **Evidência disponível:** `docs/investigations/NEXTENDO_SESSION_FINDINGS.md`, `docs/BCAT_LOCAL_CACHE.md` e capturas em `/var/tmp/pokev-bcat-exp/capture/ice_udp_exp-*.log`.
- **Solução implementada:** Serviço BCAT local completo (`runtime/services/bcat.c`) + instrumentação passiva read-only para confirmar o estado real da máquina PIA sem alterar produção.
- **Resultado da validação:** Host conseguiu ficar online, sincronizar BCAT (`Done`, `result 0x0`) e criar Union Circle de forma estável, formulando a hipótese (depois comprovada) de que a negociação P2P/ICE só avança quando um segundo jogador tenta entrar.

### 7. Análise de `AllocateIceServerSet` e interpretação dos servidores STUN/TURN
- **Sintoma:** Não havia confirmação de que o jogo recebia e aceitava a configuração ICE/STUN/TURN vinda do Nextendo.
- **Causa identificada:** Era necessário rastrear a desserialização interna da resposta de `AllocateIceServerSet` no código recompilado sem ler credenciais sensíveis.
- **Evidência disponível:** Análise estática mapeou a cadeia `f_700051f5e4` (`AllocateIceServerSet`) → `f_7000554ea0` → `f_70004e6de0` → `nn::pia::npln::IceServerConfigGetter` (vtable `0x70043e8100`) → `TurnJob::WaitServerConfig` (`f_70007184cc`) → `TurnJob::StepResolveServerAddress` (`f_7000718690`). Capturas passivas (`ice_udp_exp` e `ice_dual_exp`) registraram apenas metadados estruturais (`pia_res=0x0`, `valid=1`, `port=3489`, sem logar usernames/senhas/HMACs).
- **Solução implementada:** Instrumentação passiva (`ice_pia_exp`, `ice_udp_exp`, `ice_dual_exp`) validada previamente com testes offline.
- **Resultado da validação:** Confirmado que tanto HOST quanto CLIENT recebem, validam e resolvem a configuração TURN UDP na porta `3489` (`ice.alloc_stub=1`, `ice.getter.get_addr=1`, `pia.turn_resolve_addr=1`).

### 8. Instrumentação dual-client para observar a comunicação entre dois jogadores
- **Sintoma:** Com apenas um cliente (host sozinho no Union Circle), não era possível observar descoberta de peers, negociação ICE ou troca de pacotes PIA entre jogadores.
- **Causa identificada:** O protocolo P2P só inicia troca de candidatos e tráfego de sessão quando um segundo cliente ingressa no grupo.
- **Evidência disponível:** Scripts `/var/tmp/pokev-bcat-exp/capture/ice_dual_exp.{py,sh}` (validados com `test_ice_dual_offline.py`, 3/3 testes) e logs simultâneos de HOST e CLIENT.
- **Solução implementada:** Instrumentação passiva simultânea rotulando explicitamente `HOST` e `CLIENT` por PID real do processo do jogo (distinguindo-o do shell launcher).
- **Resultado da validação:** Comprovou a convergência direta P2P UDP via LAN em `< 400 ms` e a sustentação de tráfego PIA bidirecional entre os dois processos.

### 9. Isolamento de duas contas Nextendo e dois `DATA_ROOT` independentes
- **Sintoma:** Executar duas instâncias na mesma máquina compartilhando diretório de dados causaria conflito de saves, cache de shaders/pipeline, logs e estado de configuração/sessão.
- **Causa identificada:** Cada instância precisa de conta Nextendo distinta (PIDs diferentes) e diretórios graváveis próprios (`data/`, `save/save_0`, `cache/`, `larecomp.ini`, `HOME`), compartilhando apenas os arquivos estáticos de jogo (`extracted/`) em modo leitura.
- **Evidência disponível:** Ambientes isolados `/var/tmp/pokev-bcat-exp/` (HOST) e `/var/tmp/pokev-nextendo-client/` (CLIENT).
- **Solução implementada:** Launcher wrapper independente para o CLIENT com `DATA_ROOT` e `HOME` exclusivos, sem copiar arquivos de autenticação do HOST, autenticando a segunda conta via fluxo OAuth normal no navegador.
- **Resultado da validação:** Ambas as instâncias rodaram simultaneamente na mesma máquina, cada uma publicando sua própria sessão Nextendo (`[nextendo] publish to runtime: ok`).

### 10. Lentidão severa sob GDB seguida de validação sem instrumentação
- **Sintoma:** Durante a captura dual-client com GDB anexado a ambos os processos, o alto volume de paradas de breakpoint em chamadas frequentes (como polling de `bsd_recvfrom` e `pia.result_err`) deixou o jogo extremamente lento.
- **Causa identificada:** Sobrecarga de `ptrace`/`SIGTRAP` gerada por dezenas de milhares de eventos por minuto em duas instâncias simultâneas (na captura instrumentada, foram dezenas de milhares de hits `UDP_RX` e `pia.transient_poll`).
- **Evidência disponível:** Comparação direta entre os logs da sessão instrumentada (`13:27`–`13:35`) e a execução posterior sem GDB (`13:41`–`13:48`).
- **Solução implementada:** Repetição do teste dual-client completo com o mesmo binário atualizado (`build/linux/x86_64/bcat-exp/PokeV-Recomp`, `GAMELIB_ID=65ac11c64c56a0bb`), mesmas contas e `DATA_ROOT`s isolados, porém **sem GDB, breakpoints ou tracing pesado**.
- **Resultado da validação:** Execução simultânea fluida das duas instâncias por ~6,5 minutos, validando todas as interações de Union Circle em tempo real e encerrando com `exit code 0` em ambos os processos.

---

## 4. A validação multiplayer real

Foram realizadas **duas sessões dual-client distintas** em **2026-12-05**, utilizando duas instâncias independentes do PokeV-Recomp na mesma máquina (mesma LAN), com duas contas Nextendo diferentes e dois diretórios `DATA_ROOT` separados. Os resultados de cada sessão são mantidos rigorosamente separados abaixo.

### 4.1 Sessão A — Captura dual-client instrumentada (com GDB, 13:27–13:35)

Esta sessão teve como objetivo observar o comportamento interno de ICE/TURN e UDP P2P quando um segundo jogador entra no Union Circle:

- **Processos:** HOST (`PID 1438019`, socket UDP local `0.0.0.0:63093`) e CLIENT (`PID 1438821`, socket UDP local `0.0.0.0:65127`), anexados simultaneamente via `ice_dual_exp.sh`.
- **Configuração ICE/TURN:** Ambas as instâncias executaram `AllocateIceServerSet`, validaram a configuração TURN UDP (`port=3489`) e executaram `TurnJob::StepResolveServerAddress` (`ice.alloc_stub=1`, `ice.getter.get_addr=1`, `pia.turn_resolve_addr=1` em ambos).
- **Tráfego PIA observado:**
  - **HOST:** `575` envios UDP registrados (`12` probes `NNCS_NAT_16B` + `563` datagramas `PIA` magic `0x32ab9864`).
  - **CLIENT:** `576` envios UDP registrados (`12` probes `NNCS_NAT_16B` + `564` datagramas `PIA` magic `0x32ab9864`).
  - **Total combinado:** **1.127 datagramas PIA** transmitidos ao longo da sessão (~3 min 25 s de tráfego contínuo após a convergência).
- **Descoberta de candidatos e rota:** Ambos os peers tentaram candidatos LAN e WAN e convergiram para **comunicação UDP P2P direta na LAN** em `< 400 ms`, sustentando troca contínua de pacotes entre si (tamanhos frequentes como 60 B, 92 B, 220 B, 268 B, 512 B).
- **STUN/TURN relay:** `0` datagramas STUN/TURN foram enviados às portas `3488`/`3489`, pois o link P2P direto na LAN teve sucesso imediato.
- **Ressalva técnica sobre payloads:** Os payloads internos dos pacotes PIA **não foram decodificados**; portanto, nenhuma semântica específica de gameplay é atribuída a tamanhos ou campos individuais dos pacotes. Além disso, o gancho `UDP_RX` dessa captura registrou polling não-lido (`class=UNREAD`) no ponto de captura utilizado, enquanto a manutenção da máquina de estados bidirecional PIA e o avanço sincronizado da sessão confirmaram a recepção mútua entre as instâncias.

### 4.2 Sessão B — Validação funcional dual-client sem GDB (13:41–13:48)

Esta sessão repetiu o teste multiplayer completo **sem GDB, breakpoints ou instrumentação pesada**, avaliando o comportamento normal do emulador/recompilador:

- **Processos:** HOST (`PID 1444834`, `/var/tmp/pokev-bcat-exp/data/lasrecomp.log`) e CLIENT (`PID 1444908`, `/var/tmp/pokev-nextendo-client/data/lasrecomp.log`), executando simultaneamente por ~6,5 minutos.
- **Inicialização confirmada nos logs:** Ambas as instâncias atingiram `launcher status ready`, publicaram suas sessões (`[nextendo] publish to runtime: ok`), completaram `nifm` (`GetCurrentIpConfigInfo: ok (22 bytes)`), `acc:u0`, `ntc`, redirecionamento DNS (`sfdnsres` para `nex.nextendo.network` e `nat.nextendo.network`), sincronização local `bcat` (`Done`, `result 0x0`) e tráfego contínuo via `bsd:u`.
- **Funcionalidades multiplayer confirmadas em jogo:**
  - Criação de **Union Circle** pelo HOST.
  - Entrada do **CLIENT** no grupo.
  - Descoberta mútua dos dois jogadores.
  - Interação entre os jogadores no mundo aberto.
  - Visualização em tempo real das ações do outro jogador.
  - Interação durante batalhas.
  - Comunicação UDP P2P estável entre as instâncias.
  - Execução simultânea fluida, sem a lentidão extrema observada durante a captura com GDB.
- **Encerramento:** Ambas as instâncias finalizaram de forma limpa (`exit code 0`, sem crashes ou `SIGSEGV`).
- **Nota de separação:** As contagens de pacotes PIA (> 1.100 pacotes) pertencem exclusivamente à **Sessão A** (instrumentada); a **Sessão B** não utilizou captura de pacotes por breakpoint e validou o comportamento funcional e de desempenho normal.

---

## 5. Matriz de componentes e status de validação

| Componente | Arquivos principais | Papel no fluxo online | Status de implementação | Status de validação |
|---|---|---|---|---|
| **Nextendo OAuth2 PKCE + `nex_token` + `network-config`** | `runtime/services/nextendo_auth.{c,h}`, `runtime/ui/launcher.mm` | Essencial (autenticação e configuração do servidor) | Implementado (somente em memória) | **Validado em runtime** (2 contas simultâneas) + testes unitários |
| **Handoff de sessão em memória** | `runtime/services/nextendo_id_token.{c,h}` | Essencial (entrega segura ao runtime) | Implementado | **Validado em runtime** (`publish to runtime: ok`) + testes |
| **`acc:u0` + BAAS JWT RS256 efêmero** | `runtime/services/acc.c`, `runtime/services/nextendo_experiment.{c,h}` | Essencial (habilita `NsaIdTokenRetriever` via `npln-reference`) | Implementado (opt-in) | **Validado em runtime** (aceito pelo Nextendo em `Auth/IssueToken`) + testes |
| **`nifm:u/s/a` (incl. `GetCurrentIpConfigInfo` cmd 15)** | `runtime/services/nifm.c` | Essencial (estado de rede e IPv4 local) | Implementado | **Validado em runtime** (`ok (22 bytes)`) + `test_nifm_get_current_ip_config_info` |
| **`sfdnsres`, `nsd:u/a`, `ntc`, `net_common`** | `runtime/services/{sfdnsres,nsd,ntc,net_common}.c` | Essencial (DNS seletivo, ambiente, relógio UTC) | Implementado | **Validado em runtime** + `tools/test_net_services.py` |
| **`bsd:u`, `bsd:s`, `bsdcfg`** | `runtime/services/bsd.c` | Essencial (todo TCP/TLS/gRPC, NNCS e PIA UDP) | Implementado | **Validado em runtime** (2 instâncias em Union Circle) + testes |
| **Raízes TLS para gRPC/OpenSSL do jogo** | `runtime/services/nextendo_grpc_roots.{c,h}` | Essencial (confiança na CA do Nextendo pelo gRPC do jogo) | Implementado (camada RomFS + hook `getenv`) | **Validado em runtime** + `test_grpc_roots` |
| **`ssl` HLE (`nn::ssl`) e `tls_peek`** | `runtime/services/ssl.c`, `runtime/services/tls_peek.{c,h}` | Auxiliar / diagnóstico (Violet usa OpenSSL próprio no NPLN) | Implementado | **Validado em testes unitários** (`test_tls_handshake`, `test_tls_peek`) |
| **NPLN gRPC (`Auth`, `Gamesync`, `Matchmaking`, `Ugcstore`)** | Código recompilado do jogo sobre `bsd:u` | Essencial (login, sessão, signaling) | Nativo do jogo suportado pelo runtime | **Validado em runtime** (Union Circle completo) |
| **PIA UDP P2P + NNCS NAT probe** | Código recompilado do jogo sobre `bsd:u` | Essencial (transporte P2P de gameplay) | Nativo do jogo suportado pelo runtime | **Validado em LAN** (2 instâncias; WAN pendente) |
| **ICE / STUN / TURN config (`AllocateIceServerSet`)** | Código recompilado do jogo (validado por captura passiva) | Essencial para fallback NAT restritivo | Recepção/resolução confirmadas | **Configuração validada; relay TURN não exercitado** |
| **BCAT local offline (`bcat:u/s/a/m`)** | `runtime/services/bcat.{c,h}`, `docs/BCAT_LOCAL_CACHE.md` | Isolamento / desbloqueio do sync de menu (sem rede) | Implementado (leitura local verificada por MD5) | **Validado em runtime** (`Done`, `0x0`) + `tools/test_bcat.py` |
| **Applets (`ErrorViewer` `0xe`, `Web` `0x13`)** | `runtime/services/am.c` | Compatibilidade de fluxo e diagnóstico | Implementado | **Validado em runtime** + `test_web_applet_terminated`, `test_error_applet_code_log` |
| **`ldn:u` (suporte mínimo offline)** | `runtime/services/ldn.c` | Evita `SIGSEGV` no modo offline (não usado no online) | Implementado (fail-clean `0x2CCB`/`0x40CB`) | **Validado em runtime offline** + `test_ldn_u_service` + UBSan |

---

## 6. O que ainda não foi validado (limitações conhecidas)

Para evitar afirmações além da evidência atual, os seguintes cenários permanecem **não validados**:

- **Multiplayer entre redes diferentes (WAN):** Ambas as sessões dual-client ocorreram na mesma máquina e na mesma LAN.
- **NAT traversal fora da mesma LAN:** Comportamento atrás de NATs simétricos, CGNAT ou firewalls restritivos entre redes distintas ainda não foi testado.
- **Necessidade e funcionamento efetivo do relay TURN:** Embora ambos os clientes tenham recebido e resolvido o servidor TURN UDP na porta `3489`, nenhum pacote STUN/TURN foi enviado porque o P2P direto na LAN convergiu imediatamente. Fluxos de `Allocate`, `CreatePermission` e `ChannelBind` continuam pendentes de validação.
- **Surprise Trade:** Não testado em execução real.
- **Tera Raid online (hospedar/entrar com múltiplos jogadores):** Não testado em execução real.
- **Link Trade e Link Battle:** Não testados em sessão dual-client no PokeV-Recomp.
- **Multiplayer com mais de dois participantes (3 ou 4 jogadores):** Apenas 2 instâncias (HOST + CLIENT) foram testadas simultaneamente.
- **Compatibilidade com outras versões do jogo e com Pokémon Scarlet:** Toda a validação foi executada exclusivamente em **Pokémon Violet 4.0.0**.
- **LDN / Local Wireless:** Mantido explicitamente como trabalho futuro independente; não é requisito para o multiplayer online Nextendo já validado.

---

## 7. Importância técnica

Este marco demonstra que o PokeV-Recomp já é capaz de executar uma **sessão multiplayer online real de Pokémon Violet 4.0.0** entre duas instâncias recompiladas estaticamente, sem modificar o código compilado do jogo (`GAMELIB_ID` preservado) e mantendo o modo offline como padrão.

Tecnicamente, o resultado é relevante porque comprova a integridade de ponta a ponta de toda a pilha necessária para satisfazer o executável original do Nintendo Switch:

- **Contratos de sistema do Horizon OS** (`acc:u0`, `nifm`, `nsd`, `ntc`, `sfdnsres`, `bsd`, `bcat`, `am`);
- **Autenticação e segurança** (OAuth2 PKCE no launcher, handoff apenas em memória, JWT RS256 com `nex_token`, confiança de CA injetada para o gRPC/OpenSSL embutido do jogo);
- **Camadas de protocolo de rede** (DNS seletivo, sockets não-bloqueantes ABI FreeBSD/Switch, TLS + HTTP/2 + gRPC para NPLN/Gamesync, probes NAT NNCS, configuração ICE/TURN e transporte UDP P2P PIA).

Esse registro estabelece uma base sólida e reproduzível para as próximas etapas: validação em redes distintas (WAN + TURN relay), expansão de testes para Tera Raids / Link Trade / Link Battle / 3–4 jogadores e eventual suporte a outras versões e a Pokémon Scarlet.

---

## 8. Referências no repositório

- **Documentação anterior relacionada:**
  - [`docs/investigations/NEXTENDO_IMPLEMENTATION_PLAN.md`](investigations/NEXTENDO_IMPLEMENTATION_PLAN.md)
  - [`docs/investigations/NEXTENDO_BAAS_AUTH_BLOCKER.md`](investigations/NEXTENDO_BAAS_AUTH_BLOCKER.md)
  - [`docs/investigations/NEXTENDO_SESSION_FINDINGS.md`](investigations/NEXTENDO_SESSION_FINDINGS.md)
  - [`docs/BCAT_LOCAL_CACHE.md`](BCAT_LOCAL_CACHE.md)
- **Testes automatizados existentes:**
  - [`tools/test_net_services.py`](../tools/test_net_services.py) / [`tools/test_net_services.c`](../tools/test_net_services.c)
  - [`tools/test_bcat.py`](../tools/test_bcat.py) / [`tools/test_bcat.c`](../tools/test_bcat.c)
