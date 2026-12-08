# Passive, sanitized dual-client (HOST / CLIENT) GDB instrumentation for PokeV-Recomp
# Nextendo ICE / TURN / PIA UDP validation.
#
# Improvements over ice_udp_exp.py:
# - Role-tagged (HOST / CLIENT) + wall-clock timestamps (HH:MM:SS.mmm) + PID on every line
#   for cross-process timeline correlation without log collisions.
# - Captures BOTH UDP SendTo AND UDP RecvFrom payload classification (via native GDB
#   condition `r > 0 && bs->type == 2` on nxe_rx + parent bsd_handler frame -> zero overhead
#   on EAGAIN polls!).
# - Tracks fd -> local Bind IP:port and prints local + remote endpoints on every UDP packet.
# - Classifies STUN, TURN, TURN_CHANNEL_DATA, PIA (0x32ab9864), NNCS_NAT_16B, and UNKNOWN
#   structurally (never by port/size alone).
# - Filters transient PIA polling codes (0x2c09, 0x2c0a) into summary counters so real PIA
#   errors and ICE/TURN transitions stand out cleanly.
# - Strictly sanitized: NEVER logs TURN usernames, passwords, MESSAGE-INTEGRITY, NONCE,
#   DATA payloads, Bearer tokens, JWTs, cookies, UIDs, or Link Codes.

import datetime
import os
import re
import socket
import struct
import time

if os.environ.get("ICE_DUAL_OFFLINE_TEST") == "1":
    class _DummyBp:
        def __init__(self, *a, **kw): pass
    class _DummyGdb:
        Breakpoint = _DummyBp
        FinishBreakpoint = _DummyBp
    gdb = _DummyGdb()
else:
    import gdb

ROLE = os.environ.get("BEXP_ROLE", "HOST").upper()
PID_STR = os.environ.get("BEXP_PID", "0")
LOG_PATH = os.environ.get("BEXP_LOG", f"/var/tmp/pokev-bcat-exp/capture/ice_dual_{ROLE}.latest.log")
NM_PATH = os.environ.get("BEXP_NM", "/var/tmp/pokev-bcat-exp/capture/lasgame.nm")
TARGET_DEVINO = os.environ.get("BEXP_DEVINO", "")
MOD_SUFFIX = os.environ.get("BEXP_MOD_SUFFIX", "/lasgame.so")
CATCH_REGEX = os.environ.get("BEXP_CATCH_REGEX", "lasgame")

_t0 = time.monotonic()
_log_fp = None
_guest_installed = False
_catch_bp = None
_pending_delete_bps = []
_counts = {}
_sym_cache = {}
_fd_local_addr = {}

STUN_MAGIC_COOKIE = 0x2112A442
PIA_MAGIC_BE = 0x32AB9864

STUN_METHODS = {0x0001, 0x0101, 0x0111, 0x0011}
TURN_METHODS = {
    0x0003, 0x0103, 0x0113,  # Allocate
    0x0004, 0x0104, 0x0114,  # Refresh
    0x0006, 0x0007,          # Send / Data Indication
    0x0008, 0x0108, 0x0118,  # CreatePermission
    0x0009, 0x0109, 0x0119,  # ChannelBind
}
STUN_MSG_NAMES = {
    0x0001: "BindingReq",
    0x0101: "BindingResp",
    0x0111: "BindingErr",
    0x0003: "TurnAllocateReq",
    0x0103: "TurnAllocateResp",
    0x0113: "TurnAllocateErr",
    0x0004: "TurnRefreshReq",
    0x0104: "TurnRefreshResp",
    0x0114: "TurnRefreshErr",
    0x0006: "TurnSendInd",
    0x0007: "TurnDataInd",
    0x0008: "TurnCreatePermReq",
    0x0108: "TurnCreatePermResp",
    0x0118: "TurnCreatePermErr",
    0x0009: "TurnChannelBindReq",
    0x0109: "TurnChannelBindResp",
    0x0119: "TurnChannelBindErr",
}
STUN_ATTR_NAMES = {
    0x0001: "MAPPED-ADDR",
    0x0006: "USERNAME",
    0x0008: "MSG-INTEGRITY",
    0x0009: "ERROR-CODE",
    0x000A: "UNKNOWN-ATTRS",
    0x000C: "CHANNEL-NUM",
    0x000D: "LIFETIME",
    0x0012: "XOR-PEER-ADDR",
    0x0013: "DATA",
    0x0014: "REALM",
    0x0015: "NONCE",
    0x0016: "XOR-RELAYED-ADDR",
    0x0018: "EVEN-PORT",
    0x0019: "REQ-TRANSPORT",
    0x001A: "DONT-FRAGMENT",
    0x0020: "XOR-MAPPED-ADDR",
    0x0022: "RESERVATION-TOKEN",
    0x0024: "PRIORITY",
    0x0025: "USE-CANDIDATE",
    0x8022: "SOFTWARE",
    0x8023: "ALTERNATE-SERVER",
    0x8028: "FINGERPRINT",
    0x8029: "ICE-CONTROLLED",
    0x802A: "ICE-CONTROLLING",
}


def _wall_ts():
    now = datetime.datetime.now()
    return now.strftime("%H:%M:%S.") + f"{now.microsecond // 1000:03d}"


def _rel_ts():
    return f"t=+{time.monotonic() - _t0:.3f}s"


def log(msg):
    global _log_fp
    if _log_fp is None:
        os.makedirs(os.path.dirname(LOG_PATH), exist_ok=True)
        _log_fp = open(LOG_PATH, "a", buffering=1)
    if msg == "CAPTURE END" or (msg and "=" in msg.split()[0]):
        line = f"{msg}\n"
    else:
        line = f"{_wall_ts()} [{ROLE} pid={PID_STR}] {_rel_ts()} {msg}\n"
    _log_fp.write(line)
    _log_fp.flush()


def _bump(name):
    _counts[name] = _counts.get(name, 0) + 1
    return _counts[name]


def _read_mem(addr, size):
    if not addr or size <= 0 or size > 65536:
        return b""
    try:
        return bytes(gdb.selected_inferior().read_memory(addr, size))
    except Exception:
        return b""


def _read_u8(addr):
    b = _read_mem(addr, 1)
    return b[0] if len(b) == 1 else 0


def _read_u16(addr):
    b = _read_mem(addr, 2)
    return struct.unpack("<H", b)[0] if len(b) == 2 else 0


def _read_u32(addr):
    b = _read_mem(addr, 4)
    return struct.unpack("<I", b)[0] if len(b) == 4 else 0


def _read_u64(addr):
    b = _read_mem(addr, 8)
    return struct.unpack("<Q", b)[0] if len(b) == 8 else 0


def _cpu_reg(cpu_ptr, idx):
    return _read_u64(cpu_ptr + idx * 8)


def _cpu_from_frame():
    try:
        return int(gdb.parse_and_eval("(uint64_t)$rdi"))
    except Exception:
        return 0


def parse_bsd_sockaddr(raw):
    if len(raw) < 8:
        return f"<short:{len(raw)}>"
    fam = raw[1]
    port = struct.unpack_from(">H", raw, 2)[0]
    if fam == 2 and len(raw) >= 8:
        return f"{socket.inet_ntop(socket.AF_INET, raw[4:8])}:{port}"
    if fam in (10, 28) and len(raw) >= 24:
        return f"[{socket.inet_ntop(socket.AF_INET6, raw[8:24])}]:{port}"
    return f"<fam={fam},port={port}>"


def parse_host_sockaddr(raw):
    if len(raw) < 8:
        return f"<short:{len(raw)}>"
    fam = struct.unpack_from("<H", raw, 0)[0]
    port = struct.unpack_from(">H", raw, 2)[0]
    if fam == 2 and len(raw) >= 8:
        return f"{socket.inet_ntop(socket.AF_INET, raw[4:8])}:{port}"
    if fam == 10 and len(raw) >= 24:
        return f"[{socket.inet_ntop(socket.AF_INET6, raw[8:24])}]:{port}"
    return f"<fam={fam},port={port}>"


def classify_udp_packet(payload):
    """
    Strictly sanitized structural UDP classifier:
    STUN / TURN / TURN_CHANNEL_DATA / PIA / NNCS_NAT_16B / UNKNOWN.
    NEVER emits credential values, USERNAME, REALM, NONCE, MSG-INTEGRITY, or DATA bytes!
    """
    n = len(payload)
    if n < 4:
        return f"class=UNKNOWN len={n}"

    first4 = struct.unpack_from(">I", payload, 0)[0]

    # 1. RFC 5389 / 5766 STUN / TURN (magic cookie at bytes 4..8)
    if n >= 20:
        msg_type, msg_len, cookie = struct.unpack_from(">HHI", payload, 0)
        if cookie == STUN_MAGIC_COOKIE and (msg_type & 0xC000) == 0:
            cls = "TURN" if msg_type in TURN_METHODS else ("STUN" if msg_type in STUN_METHODS else "STUN_OR_TURN")
            mname = STUN_MSG_NAMES.get(msg_type, f"0x{msg_type:04x}")
            attrs = []
            pos = 20
            end = min(n, 20 + msg_len)
            while pos + 4 <= end and len(attrs) < 20:
                atype, alen = struct.unpack_from(">HH", payload, pos)
                pos += 4
                aname = STUN_ATTR_NAMES.get(atype, f"0x{atype:04x}")
                extra = ""
                if atype == 0x0019 and alen >= 1 and pos + 1 <= end:  # REQ-TRANSPORT (protocol byte)
                    extra = f"(proto={payload[pos]})"
                elif atype == 0x0009 and alen >= 4 and pos + 4 <= end:  # ERROR-CODE (numeric only)
                    ec = (payload[pos + 2] & 0x07) * 100 + payload[pos + 3]
                    extra = f"(code={ec})"
                elif atype == 0x000D and alen == 4 and pos + 4 <= end:  # LIFETIME (seconds)
                    extra = f"(sec={struct.unpack_from('>I', payload, pos)[0]})"
                attrs.append(f"{aname}[{alen}]{extra}")
                pos += (alen + 3) & ~3
            return f"class={cls} type={mname}(0x{msg_type:04x}) stun_len={msg_len} attrs={','.join(attrs) or 'none'}"

    # 2. Nintendo PIA UDP magic (0x32ab9864)
    if first4 == PIA_MAGIC_BE:
        hdr_extra = ""
        if n >= 12:
            w1, w2 = struct.unpack_from(">II", payload, 4)
            hdr_extra = f" hdr4_11=0x{w1:08x}_0x{w2:08x}"
        return f"class=PIA magic=0x{first4:08x} len={n}{hdr_extra}"

    # 3. RFC 5766 TURN ChannelData framing (bits 0..1 == 01, channel 0x4000..0x7FFF)
    ch_num, ch_len = struct.unpack_from(">HH", payload, 0)
    if 0x4000 <= ch_num <= 0x7FFF and (ch_len + 4) <= n <= (ch_len + 7):
        return f"class=TURN_CHANNEL_DATA channel=0x{ch_num:04x} ch_len={ch_len} len={n}"

    # 4. NNCS legacy 16-byte NAT probe/reply
    if n == 16 and first4 in (0x00000000, 0x00000065, 0x00000066, 0x00000067, 0x00000001, 0x00000002):
        return f"class=NNCS_NAT_16B first4=0x{first4:08x}"

    return f"class=UNKNOWN len={n} first4=0x{first4:08x}"


# --- Host-side BSD UDP breakpoints ---

class BsdCmdFinishBp(gdb.FinishBreakpoint):
    def __init__(self, tag, resp_ptr, fd=None, bind_addr=None):
        super().__init__(internal=True)
        self.silent = True
        self.tag = tag
        self.resp_ptr = resp_ptr
        self.fd = fd
        self.bind_addr = bind_addr

    def stop(self):
        try:
            ret = int(gdb.parse_and_eval(f"*(int32_t *)(((IpcResp *)0x{self.resp_ptr:x})->data)"))
            err = int(gdb.parse_and_eval(f"*(int32_t *)(((IpcResp *)0x{self.resp_ptr:x})->data + 4)"))
            if self.bind_addr is not None and ret == 0 and self.fd is not None:
                _fd_local_addr[self.fd] = self.bind_addr
            log(f"RET {self.tag} ret={ret} bsd_errno={err}")
        except Exception as e:
            log(f"RET {self.tag} err={e}")
        return False


class BsdUdpBp(gdb.Breakpoint):
    def __init__(self):
        super().__init__("bsd_handler", internal=True)
        self.silent = True

    def stop(self):
        try:
            cmd = int(gdb.parse_and_eval("req->cmd"))
            if cmd not in (11, 13):
                return False
            fd = int(gdb.parse_and_eval("*(int32_t *)req->data"))
            resp_ptr = int(gdb.parse_and_eval("(uint64_t)resp"))
            if cmd == 13:  # Bind
                n = _bump("bsd.bind")
                addr_p = int(gdb.parse_and_eval("req->na > 0 && req->a[0].size ? req->a[0].addr : (req->nx > 0 ? req->x[0].addr : 0)"))
                addr_sz = int(gdb.parse_and_eval("req->na > 0 && req->a[0].size ? req->a[0].size : (req->nx > 0 ? req->x[0].size : 0)"))
                sa_str = parse_bsd_sockaddr(_read_mem(addr_p, min(addr_sz, 32))) if addr_p else "<null>"
                log(f"HIT bsd.bind #{n} fd={fd} local={sa_str}")
                BsdCmdFinishBp(f"bsd.bind#{n}(fd={fd})", resp_ptr, fd=fd, bind_addr=sa_str)
            elif cmd == 11:  # SendTo
                n = _bump("bsd.sendto")
                buf_p = int(gdb.parse_and_eval("req->na > 0 && req->a[0].size ? req->a[0].addr : (req->nx > 0 ? req->x[0].addr : 0)"))
                buf_sz = int(gdb.parse_and_eval("req->na > 0 && req->a[0].size ? req->a[0].size : (req->nx > 0 ? req->x[0].size : 0)"))
                ab_p = int(gdb.parse_and_eval("req->na > 1 && req->a[1].size ? req->a[1].addr : (req->nx > 1 ? req->x[1].addr : 0)"))
                ab_sz = int(gdb.parse_and_eval("req->na > 1 && req->a[1].size ? req->a[1].size : (req->nx > 1 ? req->x[1].size : 0)"))
                dst_str = parse_bsd_sockaddr(_read_mem(ab_p, min(ab_sz, 32))) if ab_p else "<null>"
                local_str = _fd_local_addr.get(fd, "<unbound>")
                pkt = _read_mem(buf_p, min(buf_sz, 512)) if buf_p else b""
                pclass = classify_udp_packet(pkt)
                log(f"UDP_TX #{n} fd={fd} local={local_str} dst={dst_str} len={buf_sz} {pclass}")
                BsdCmdFinishBp(f"UDP_TX#{n}(fd={fd})", resp_ptr)
        except Exception as e:
            log(f"HIT bsd_handler err={e}")
        return False


class NxeRxUdpBp(gdb.Breakpoint):
    """Native-conditioned breakpoint on nxe_rx: fires ONLY when r > 0 && bs->type == 2 (UDP)."""
    def __init__(self):
        super().__init__("nxe_rx", internal=True)
        self.silent = True
        self.condition = "r > 0 && bs->type == 2"

    def stop(self):
        n = _bump("bsd.udp_rx")
        try:
            r = int(gdb.parse_and_eval("r"))
            src_p = int(gdb.parse_and_eval("(uint64_t)src"))
            slen = int(gdb.parse_and_eval("(uint32_t)slen"))
            src_str = parse_host_sockaddr(_read_mem(src_p, min(slen, 32))) if src_p and slen else "<null>"
            fd_val = -1
            pclass = "class=UNREAD"
            # Read fd & received buffer from parent bsd_handler frame (case 9 RecvFrom)
            older = gdb.newest_frame().older()
            if older is not None:
                try:
                    req_v = older.read_var("req")
                    cmd = int(req_v["cmd"])
                    if cmd == 9:
                        data_p = int(req_v["data"])
                        fd_val = _read_u32(data_p)
                        nb = int(req_v["nb"])
                        nc = int(req_v["nc"])
                        buf_addr = int(req_v["b"][0]["addr"]) if nb > 0 and int(req_v["b"][0]["size"]) else (
                            int(req_v["c"][0]["addr"]) if nc > 0 else 0
                        )
                        if buf_addr:
                            pkt = _read_mem(buf_addr, min(r, 512))
                            pclass = classify_udp_packet(pkt)
                except Exception:
                    pass
            local_str = _fd_local_addr.get(fd_val, "<unknown>")
            log(f"UDP_RX #{n} fd={fd_val} local={local_str} src={src_str} len={r} {pclass}")
        except Exception as e:
            log(f"UDP_RX #{n} err={e}")
        return False


# --- Guest-side ICE/PIA breakpoints ---

class GetterFinishBp(gdb.FinishBreakpoint):
    def __init__(self, tag, getter_ptr, out_res_ptr, call_num):
        super().__init__(internal=True)
        self.silent = True
        self.tag = tag
        self.getter_ptr = getter_ptr
        self.out_res_ptr = out_res_ptr
        self.call_num = call_num

    def stop(self):
        res_code = _read_u32(self.out_res_ptr) if self.out_res_ptr else 0
        port = _read_u16(self.getter_ptr + 0xaa8) if self.getter_ptr else 0
        parsed = _read_u8(self.getter_ptr + 0xae0) if self.getter_ptr else 0
        valid = _read_u8(self.getter_ptr + 0xae1) if self.getter_ptr else 0
        # Always log success (res==0), non-0x10408 errors, first 2 calls, or every 50th
        if res_code == 0 or res_code != 0x10408 or self.call_num <= 2 or self.call_num % 50 == 0:
            log(f"RET {self.tag} #{self.call_num} pia_res=0x{res_code:x} port={port} parsed={parsed} valid={valid}")
        return False


class IceGetterStartBp(gdb.Breakpoint):
    def __init__(self, spec):
        super().__init__(spec, internal=True)
        self.silent = True

    def stop(self):
        n = _bump("ice.getter.start")
        cpu = _cpu_from_frame()
        getter = _cpu_reg(cpu, 0)
        force = _cpu_reg(cpu, 1) & 1
        out_res = _cpu_reg(cpu, 8)
        log(f"HIT ice.getter.start #{n} force={force}")
        try:
            GetterFinishBp("ice.getter.start", getter, out_res, n)
        except Exception:
            pass
        return False


class IceGetterFinishBp(gdb.Breakpoint):
    def __init__(self, spec):
        super().__init__(spec, internal=True)
        self.silent = True

    def stop(self):
        n = _bump("ice.getter.finish")
        cpu = _cpu_from_frame()
        getter = _cpu_reg(cpu, 0)
        out_res = _cpu_reg(cpu, 8)
        try:
            GetterFinishBp("ice.getter.finish", getter, out_res, n)
        except Exception:
            pass
        return False


class IceGetterGetAddrBp(gdb.Breakpoint):
    def __init__(self, spec):
        super().__init__(spec, internal=True)
        self.silent = True

    def stop(self):
        n = _bump("ice.getter.get_addr")
        cpu = _cpu_from_frame()
        getter = _cpu_reg(cpu, 0)
        out_res = _cpu_reg(cpu, 8)
        try:
            GetterFinishBp("ice.getter.get_addr", getter, out_res, n)
        except Exception:
            pass
        return False


class SimpleGuestBp(gdb.Breakpoint):
    def __init__(self, spec, name, read_turn_port=False):
        super().__init__(spec, internal=True)
        self.silent = True
        self.name = name
        self.read_turn_port = read_turn_port

    def stop(self):
        n = _bump(self.name)
        cpu = _cpu_from_frame()
        x0 = _cpu_reg(cpu, 0)
        lr = _cpu_reg(cpu, 30)
        extra = f" turn_port={_read_u16(x0 + 0x490)}" if (self.read_turn_port and x0) else ""
        log(f"HIT {self.name} #{n} lr=0x{lr:x}{extra}")
        return False


class PiaRealErrBp(gdb.Breakpoint):
    """Ignore transient polling codes 0x2c09 and 0x2c0a; log real PIA errors cleanly."""
    def __init__(self, spec):
        super().__init__(spec, internal=True)
        self.silent = True

    def stop(self):
        cpu = _cpu_from_frame()
        src_ptr = _cpu_reg(cpu, 1)
        code = _read_u32(src_ptr) if src_ptr else 0
        if code == 0:
            return False
        if code in (0x2C09, 0x2C0A):
            _bump("pia.transient_poll")
            return False
        n = _bump(f"pia.err_0x{code:x}")
        if code == 0x10408 and n > 3 and n % 100 != 0:
            return False
        if n <= 20 or n % 50 == 0:
            lr = _cpu_reg(cpu, 30)
            log(f"HIT pia.err code=0x{code:x} #{n} lr=0x{lr:x}")
        return False


def _load_nm_symbols():
    if _sym_cache or not os.path.exists(NM_PATH):
        return _sym_cache
    with open(NM_PATH, "r") as f:
        for line in f:
            p = line.strip().split()
            if len(p) >= 3:
                try:
                    _sym_cache[p[2]] = int(p[0], 16)
                except ValueError:
                    pass
    return _sym_cache


def _find_gamelib_base():
    try:
        pid = gdb.selected_inferior().pid
        base = None
        inode_ok = False
        with open(f"/proc/{pid}/maps", "r") as f:
            for line in f:
                parts = line.strip().split(None, 5)
                if len(parts) < 6:
                    continue
                mpath = parts[5].split(" (deleted)")[0].strip()
                if not mpath.endswith(MOD_SUFFIX):
                    continue
                addr = int(parts[0].split("-")[0], 16)
                if base is None or addr < base:
                    base = addr
                if TARGET_DEVINO and os.path.exists(mpath):
                    st = os.stat(mpath)
                    if f"{st.st_dev}:{st.st_ino}" == TARGET_DEVINO:
                        inode_ok = True
                elif not TARGET_DEVINO:
                    inode_ok = True
        if base is not None:
            return base, inode_ok
    except Exception:
        pass
    return None, False


def _install_host_breakpoints():
    ok = 0
    for name, ctor in [("bsd_handler", BsdUdpBp)]:
        try:
            ctor()
            ok += 1
        except Exception as e:
            log(f"WARN host_bp_failed sym={name} err={e}")
    log(f"READY_HOST role={ROLE} pid={PID_STR} breakpoints={ok}/1")


def _install_guest_breakpoints(base):
    global _guest_installed
    if _guest_installed:
        return True
    syms = _load_nm_symbols()
    specs = [
        ("f_700051f5e4", lambda s: SimpleGuestBp(s, "ice.alloc_stub")),
        ("f_700070ed1c", lambda s: IceGetterStartBp(s)),
        ("f_700070effc", lambda s: IceGetterFinishBp(s)),
        ("f_700070ef6c", lambda s: IceGetterGetAddrBp(s)),
        ("f_7000718690", lambda s: SimpleGuestBp(s, "pia.turn_resolve_addr", read_turn_port=True)),
        ("f_70007017c0", lambda s: SimpleGuestBp(s, "pia.wan_wait_nat")),
        ("f_70007019f8", lambda s: SimpleGuestBp(s, "pia.wan_wait_relay")),
        ("f_7000700664", lambda s: SimpleGuestBp(s, "pia.nat_start")),
        ("f_700070d8e0", lambda s: SimpleGuestBp(s, "pia.create_mesh")),
        ("f_700070dd1c", lambda s: SimpleGuestBp(s, "pia.join_mesh")),
        ("f_70018d5a58", lambda s: SimpleGuestBp(s, "pia.proto_0x7c_send")),
    ]
    ok = 0
    for sym, ctor in specs:
        off = syms.get(sym)
        if off is None:
            log(f"WARN guest_sym_missing sym={sym}")
            continue
        try:
            ctor(f"*0x{base + off:x}")
            ok += 1
        except Exception as e:
            log(f"WARN guest_bp_failed sym={sym} err={e}")
    _guest_installed = ok == len(specs)
    log(f"READY_GUEST role={ROLE} pid={PID_STR} breakpoints={ok}/{len(specs)}")
    return _guest_installed


def _flush_pending_deletes():
    while _pending_delete_bps:
        bp = _pending_delete_bps.pop()
        try:
            bp.delete()
        except Exception:
            pass


def runloop():
    global _catch_bp
    _install_host_breakpoints()

    base, ino_ok = _find_gamelib_base()
    if base is not None:
        log("attached_before_gamelib=false")
        log(f"gamelib_inode_ok={'true' if ino_ok else 'false'}")
        _install_guest_breakpoints(base)
    else:
        log("attached_before_gamelib=true")
        log("install_via_catch_load=true")
        gdb.execute(f"catch load {CATCH_REGEX}", to_string=True)
        bps = gdb.breakpoints() or []
        if bps:
            _catch_bp = bps[-1]

    while True:
        _flush_pending_deletes()
        try:
            gdb.execute("continue")
        except KeyboardInterrupt:
            log("stop_reason=SIGINT")
            break
        except gdb.error as e:
            msg = str(e)
            if "not being run" in msg or "exited" in msg:
                log("stop_reason=process_exited")
                break
            log(f"gdb_error={msg}")
            break

        inf = gdb.selected_inferior()
        if not inf or not inf.is_valid() or not inf.threads():
            log("stop_reason=inferior_gone")
            break

        if not _guest_installed:
            base, ino_ok = _find_gamelib_base()
            if base is not None:
                log(f"gamelib_inode_ok={'true' if ino_ok else 'false'}")
                if _install_guest_breakpoints(base) and _catch_bp is not None:
                    _pending_delete_bps.append(_catch_bp)
                    _catch_bp = None

    summary = " ".join(f"{k}={v}" for k, v in sorted(_counts.items()))
    log(f"SUMMARY {summary or 'none'}")
