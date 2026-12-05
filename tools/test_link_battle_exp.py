#!/usr/bin/env python3
"""Offline unit tests for tools/za/link_battle_exp.py (passive Link Battle instrumentation)."""
import importlib.util
import os
import socket
import struct
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "tools" / "za" / "link_battle_exp.py"


def load_module(log_path: Path, nm_path: Path, role: str = "HOST", pid: str = "4242"):
    os.environ["ICE_DUAL_OFFLINE_TEST"] = "1"
    os.environ["BEXP_LOG"] = str(log_path)
    os.environ["BEXP_NM"] = str(nm_path)
    os.environ["BEXP_ROLE"] = role
    os.environ["BEXP_PID"] = pid
    spec = importlib.util.spec_from_file_location("link_battle_exp_mod", SCRIPT)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def test_packet_classification_and_sanitization(mod):
    # PIA magic 0x32ab9864 (big-endian) with a canary payload that must never appear in output
    pia = struct.pack(">I", 0x32AB9864) + b"SECRET_TOKEN_CANARY" + b"\x00" * 229
    out = mod.classify_udp_packet(pia)
    assert "class=PIA" in out, f"expected class=PIA, got {out}"
    assert "SECRET_TOKEN_CANARY" not in out

    # NNCS NAT probe (16 bytes)
    nncs = struct.pack(">I", 0x00000065) + b"\x00" * 12
    out = mod.classify_udp_packet(nncs)
    assert "class=NNCS_NAT_16B" in out, f"expected class=NNCS_NAT_16B, got {out}"

    # STUN Binding Request (magic cookie 0x2112a442 at bytes 4..8)
    stun = struct.pack(">HHI", 0x0001, 0, 0x2112A442) + b"\x11" * 12
    out = mod.classify_udp_packet(stun)
    assert "class=STUN" in out, f"expected class=STUN, got {out}"

    # TURN Allocate Request (method 0x0003) with USERNAME attribute canary (must not leak value)
    uname = b"SECRET_TURN_USER"
    attr = struct.pack(">HH", 0x0006, len(uname)) + uname
    turn = struct.pack(">HHI", 0x0003, len(attr), 0x2112A442) + b"\x22" * 12 + attr
    out = mod.classify_udp_packet(turn)
    assert "class=TURN" in out, f"expected class=TURN, got {out}"
    assert "SECRET_TURN_USER" not in out


def test_sockaddr_parsers(mod):
    # Switch/FreeBSD sockaddr_in: len(1), family(1)=2, port(2 BE), addr(4)
    raw_bsd = struct.pack(">BBH4s", 16, 2, 10025, socket.inet_aton("192.168.1.50")) + b"\x00" * 8
    assert mod.parse_bsd_sockaddr(raw_bsd) == "192.168.1.50:10025"

    # Host Linux sockaddr_in: family(2 LE)=2, port(2 BE), addr(4)
    raw_host = struct.pack("<H", 2) + struct.pack(">H4s", 3489, socket.inet_aton("10.0.0.1")) + b"\x00" * 8
    assert mod.parse_host_sockaddr(raw_host) == "10.0.0.1:3489"


def test_guest_breakpoints_and_no_heavy_polling():
    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        log_path = td_path / "lb.log"
        nm_path = td_path / "lasgame.nm"
        # Provide all 11 expected symbols (and intentionally include the old heavy symbol to verify it's NOT installed)
        syms = [
            ("0000000001000100", "f_700051f5e4"),
            ("0000000001000200", "f_700070ed1c"),
            ("0000000001000300", "f_700070effc"),
            ("0000000001000400", "f_700070ef6c"),
            ("0000000001000500", "f_7000718690"),
            ("0000000001000600", "f_70007017c0"),
            ("0000000001000700", "f_70007019f8"),
            ("0000000001000800", "f_7000700664"),
            ("0000000006b8bf70", "f_700070d8e0"),  # CreateMesh
            ("0000000006b8cc20", "f_700070dd1c"),  # JoinMesh
            ("000000000be61c80", "f_70018d5a58"),  # pia.proto_0x7c_send
            ("0000000009999999", "f_7000bbd7c0"),  # Old heavy PiaRealErrBp (must NOT be installed)
        ]
        nm_path.write_text("\n".join(f"{addr} t {name}" for addr, name in syms) + "\n")

        mod = load_module(log_path, nm_path, role="HOST", pid="9001")
        test_packet_classification_and_sanitization(mod)
        test_sockaddr_parsers(mod)

        # Install host + guest breakpoints using stub gdb.Breakpoint
        installed_specs = []
        orig_init = mod.gdb.Breakpoint.__init__

        def track_init(self, spec="", *args, **kwargs):
            installed_specs.append(spec)
            orig_init(self, spec, *args, **kwargs)

        mod.gdb.Breakpoint.__init__ = track_init
        mod._install_host_breakpoints()
        ok = mod._install_guest_breakpoints(0x7000000000)
        assert ok is True, "expected all 11 guest breakpoints to install cleanly"

        # Verify host breakpoints: bsd_handler only, NO nxe_rx
        assert "bsd_handler" in installed_specs
        assert "nxe_rx" not in installed_specs

        # Verify CreateMesh, JoinMesh, pia.proto_0x7c_send are installed, and heavy f_7000bbd7c0 is NOT
        base = 0x7000000000
        assert f"*0x{base + 0x6b8bf70:x}" in installed_specs, "CreateMesh (f_700070d8e0) missing"
        assert f"*0x{base + 0x6b8cc20:x}" in installed_specs, "JoinMesh (f_700070dd1c) missing"
        assert f"*0x{base + 0xbe61c80:x}" in installed_specs, "pia.proto_0x7c_send (f_70018d5a58) missing"
        assert f"*0x{base + 0x9999999:x}" not in installed_specs, "Heavy PiaRealErrBp must not be installed"

        # Simulate firing the 3 new guest breakpoints
        for name in ("pia.create_mesh", "pia.join_mesh", "pia.proto_0x7c_send"):
            bp = mod.SimpleGuestBp("*0x1", name)
            assert bp.stop() is False  # strictly passive: never halts inferior

        text = log_path.read_text()
        assert "READY_HOST role=HOST pid=9001 breakpoints=1/1" in text
        assert "READY_GUEST role=HOST pid=9001 breakpoints=11/11" in text
        assert "HIT pia.create_mesh #1" in text
        assert "HIT pia.join_mesh #1" in text
        assert "HIT pia.proto_0x7c_send #1" in text
        assert "SECRET_TOKEN_CANARY" not in text

    print("ok   link_battle_exp offline tests (11/11 guest bps, 1/1 host bp, no heavy polling, sanitized)")


if __name__ == "__main__":
    test_guest_breakpoints_and_no_heavy_polling()
