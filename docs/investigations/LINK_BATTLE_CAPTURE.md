# Link Battle Passive Instrumentation (`tools/za/link_battle_exp.{py,sh}`)

**Target:** Pokémon Violet **4.0.0** (`lasgame.so`)  
**Purpose:** Diagnose why **Link Battle** (`NbrSingle` / `NbrDouble` / `NbrMulti`) matches two players over Nextendo Gamesync (`51.178.29.194:8463`), allows rule and Pokémon selection, and then stalls after team confirmation (sending only a single 252 B / 284 B PIA UDP datagram with 0 B received).

---

## 1. Breakpoints Installed (Low-Frequency, Strictly Passive)

All breakpoints return `False` (never halt the game or modify memory/registers) and log only timestamps, role (`HOST`/`CLIENT`), PID, direction/length/class, and structural metadata. No credentials, tokens, usernames, passwords, HMACs, or raw PIA payloads are logged.

### Host (`1/1`)
- `bsd_handler` (`bind` + `sendto`): logs local bind address/port, TX destination IP:port, byte length, packet class (`PIA`, `STUN`, `TURN`, `NNCS_NAT_16B`, etc.), and return value/`bsd_errno`.

### Guest (`11/11`, Violet 4.0.0 `main` offsets via `lasgame.nm`)
- `f_700051f5e4` (`ice.alloc_stub` — `AllocateIceServerSet`)
- `f_700070ed1c` (`ice.getter.start` — `IceServerConfigGetter`)
- `f_700070effc` (`ice.getter.finish`)
- `f_700070ef6c` (`ice.getter.get_addr`)
- `f_7000718690` (`pia.turn_resolve_addr` — `TurnJob::StepResolveServerAddress`, port only)
- `f_70007017c0` (`pia.wan_wait_nat`)
- `f_70007019f8` (`pia.wan_wait_relay`)
- `f_7000700664` (`pia.nat_start`)
- `f_700070d8e0` (`pia.create_mesh` — `AttachMeshJob::CreateMesh`, host path)
- `f_700070dd1c` (`pia.join_mesh` — `AttachMeshJob::JoinMesh`, client path)
- `f_70018d5a58` (`pia.proto_0x7c_send` — post-match PIA protocol `0x7c` sub-session setup)

### Intentionally Omitted (Performance)
- `nxe_rx` (`bsd_recvfrom` polling, ~45k hits/session) and `f_7000bbd7c0` (`pia.result_err` polling, ~300k hits/session) are omitted to prevent GDB stop/resume slowdown during live two-client sessions.

---

## 2. Usage

```bash
tools/za/link_battle_exp.sh HOST <HOST_PID> &
tools/za/link_battle_exp.sh CLIENT <CLIENT_PID> &
```

Logs are written to `${BEXP_DIR:-/var/tmp/pokev-bcat-exp}/capture/link_battle_<ROLE>.latest.log`.

---

## 3. Validation & Limitations

- **Offline unit tests:** `python3 tools/test_link_battle_exp.py` validates packet classification, sockaddr parsing, exact 11/11 guest + 1/1 host breakpoint registration, absence of high-frequency polling hooks, passive `stop() -> False`, and canary sanitization.
- **Limitations:**
  - Symbols/offsets are specific to Pokémon Violet **4.0.0**.
  - Because `nxe_rx` is intentionally omitted for fluidity, UDP RX packet contents are not captured by this script (use runtime `[npln-stage]` byte counters in `lasrecomp.log` alongside TX logs).
  - Live Link Battle capture is currently awaiting Nextendo's `nncs1` (`51.178.29.194:10025`) UDP endpoint returning to service (observed timing out with `ErrorCode 2318-0201` on 2026-12-05).
