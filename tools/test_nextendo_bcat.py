#!/usr/bin/env python3
"""Compile and run standalone loopback HTTPS + security regression tests for runtime/services/nextendo_bcat.c."""
import http.server
import os
import shlex
import socket
import ssl
import struct
import subprocess
import tempfile
import threading
import time
import zipfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def gen_cert(td: Path, prefix: str):
    key = td / f"{prefix}.key"
    crt = td / f"{prefix}.crt"
    cfg = td / f"{prefix}.cnf"
    cfg.write_text(
        "[req]\ndistinguished_name=dn\nx509_extensions=ext\nprompt=no\n"
        "[dn]\nCN=127.0.0.1\n"
        "[ext]\nbasicConstraints=CA:TRUE\nsubjectAltName=IP:127.0.0.1\n",
        encoding="utf-8",
    )
    subprocess.run(
        [
            "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
            "-keyout", str(key), "-out", str(crt), "-days", "1",
            "-config", str(cfg),
        ],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    return key, crt


def make_raw_zip(entries):
    out = bytearray()
    cd = bytearray()
    for name, raw_comp, uncomp_sz, crc, method, ext_attr, made_by in entries:
        nb = name.encode("utf-8")
        lfh_off = len(out)
        out += struct.pack(
            "<IHHHHHIIIHH",
            0x04034B50, 20, 0, method, 0, 0, crc, len(raw_comp), uncomp_sz, len(nb), 0
        )
        out += nb + raw_comp
        cd += struct.pack(
            "<IHHHHHHIIIHHHHHII",
            0x02014B50, made_by, 20, 0, method, 0, 0, crc, len(raw_comp), uncomp_sz,
            len(nb), 0, 0, 0, 0, ext_attr, lfh_off
        )
        cd += nb
    cd_off = len(out)
    out += cd
    out += struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, len(entries), len(entries), len(cd), cd_off, 0)
    return bytes(out)


def deflate_raw(data: bytes) -> bytes:
    co = zlib.compressobj(9, zlib.DEFLATED, -15)
    return co.compress(data) + co.flush()


def build_fixtures(fix_dir: Path):
    # 1. Valid ZIP (Stored + Deflate)
    p_valid = fix_dir / "valid.zip"
    with zipfile.ZipFile(p_valid, "w") as zf:
        zf.writestr("raid/event_raid_identifier_3_0_0", b"\x1d\xde\xc3\x78", compress_type=zipfile.ZIP_STORED)
        zf.writestr("raid/raid_priority_array_3_0_0", b"A" * 88, compress_type=zipfile.ZIP_DEFLATED)
        zf.writestr("normal/distribution_internet", b"DIST" * 512, compress_type=zipfile.ZIP_DEFLATED)

    # 7. Bad CRC
    payload = b"hello-bcat-crc-test"
    bad_crc = (zlib.crc32(payload) ^ 0x12345678) & 0xFFFFFFFF
    (fix_dir / "bad_crc.zip").write_bytes(
        make_raw_zip([("raid/a.bin", deflate_raw(payload), len(payload), bad_crc, 8, 0o100644 << 16, 3 << 8)])
    )

    # 8-12: Traversal, symlink, ZIP bomb, invalid names, oversized file
    ok_crc = zlib.crc32(b"x") & 0xFFFFFFFF
    (fix_dir / "traversal_dotdot.zip").write_bytes(make_raw_zip([("../escape/a.bin", b"x", 1, ok_crc, 0, 0o100644 << 16, 3 << 8)]))
    (fix_dir / "traversal_abs.zip").write_bytes(make_raw_zip([("/etc/passwd", b"x", 1, ok_crc, 0, 0o100644 << 16, 3 << 8)]))
    (fix_dir / "traversal_backslash.zip").write_bytes(make_raw_zip([("raid\\a.bin", b"x", 1, ok_crc, 0, 0o100644 << 16, 3 << 8)]))
    (fix_dir / "symlink.zip").write_bytes(
        make_raw_zip([("raid/link.bin", b"/etc/passwd", 11, zlib.crc32(b"/etc/passwd") & 0xFFFFFFFF, 0, 0o120777 << 16, 3 << 8)])
    )
    bomb_raw = b"\x00" * (256 * 1024)
    (fix_dir / "zip_bomb.zip").write_bytes(
        make_raw_zip([("raid/bomb.bin", deflate_raw(bomb_raw), 1024, zlib.crc32(bomb_raw) & 0xFFFFFFFF, 8, 0o100644 << 16, 3 << 8)])
    )
    (fix_dir / "invalid_name_root.zip").write_bytes(make_raw_zip([("rootfile.bin", b"x", 1, ok_crc, 0, 0o100644 << 16, 3 << 8)]))
    (fix_dir / "invalid_name_dot.zip").write_bytes(make_raw_zip([("raid/bad.", b"x", 1, ok_crc, 0, 0o100644 << 16, 3 << 8)]))
    (fix_dir / "invalid_name_nested.zip").write_bytes(make_raw_zip([("raid/sub/a.bin", b"x", 1, ok_crc, 0, 0o100644 << 16, 3 << 8)]))
    big = b"Z" * (70 * 1024)
    (fix_dir / "oversized_file.zip").write_bytes(
        make_raw_zip([("raid/big.bin", deflate_raw(big), len(big), zlib.crc32(big) & 0xFFFFFFFF, 8, 0o100644 << 16, 3 << 8)])
    )

    # MEDIUM-1a: 50 CD entries sharing 1 LFH
    p50 = b"A" * 4096
    c50 = deflate_raw(p50)
    crc50 = zlib.crc32(p50) & 0xFFFFFFFF
    lfh50 = struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, 0, 8, 0, 0, crc50, len(c50), len(p50), 8, 0) + b"raid/a00" + c50
    cd50 = bytearray()
    for i in range(50):
        nm = f"raid/a{i:02d}".encode()
        cd50 += struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 3 << 8, 20, 0, 8, 0, 0, crc50, len(c50), len(p50), len(nm), 0, 0, 0, 0, 0o100644 << 16, 0) + nm
    (fix_dir / "shared_lfh.zip").write_bytes(lfh50 + bytes(cd50) + struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, 50, 50, len(cd50), len(lfh50), 0))

    # MEDIUM-1b: LFH filename != CD filename
    p2 = b"hello"
    crc2 = zlib.crc32(p2) & 0xFFFFFFFF
    lfh_diff = struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, 0, 0, 0, 0, crc2, len(p2), len(p2), 7, 0) + b"../evil" + p2
    cd_ok = struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 3 << 8, 20, 0, 0, 0, 0, crc2, len(p2), len(p2), 11, 0, 0, 0, 0, 0o100644 << 16, 0) + b"raid/ok.bin"
    (fix_dir / "lfh_name_diff.zip").write_bytes(lfh_diff + cd_ok + struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, 1, 1, len(cd_ok), len(lfh_diff), 0))

    # MEDIUM-1c: LFH size != CD size
    lfh_sz = struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, 0, 0, 0, 0, crc2, len(p2) + 1, len(p2), 11, 0) + b"raid/ok.bin" + p2
    (fix_dir / "lfh_size_diff.zip").write_bytes(lfh_sz + cd_ok + struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, 1, 1, len(cd_ok), len(lfh_sz), 0))

    # MEDIUM-1d: Overlapping LFH ranges (entry 2 starts inside entry 1's data)
    inner = struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, 0, 0, 0, 0, ok_crc, 1, 1, 10, 0) + b"raid/b.bin" + b"x"
    outer_crc = zlib.crc32(inner) & 0xFFFFFFFF
    outer_lfh = struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, 0, 0, 0, 0, outer_crc, len(inner), len(inner), 10, 0) + b"raid/a.bin" + inner
    inner_off = 30 + 10
    cd_ov = (
        struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 3 << 8, 20, 0, 0, 0, 0, outer_crc, len(inner), len(inner), 10, 0, 0, 0, 0, 0o100644 << 16, 0) + b"raid/a.bin"
        + struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 3 << 8, 20, 0, 0, 0, 0, ok_crc, 1, 1, 10, 0, 0, 0, 0, 0o100644 << 16, inner_off) + b"raid/b.bin"
    )
    (fix_dir / "overlapping.zip").write_bytes(outer_lfh + cd_ov + struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, 2, 2, len(cd_ov), len(outer_lfh), 0))

    # MEDIUM-1e: entries_on_this_disk (2) != total_entries (1)
    lfh_std = struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, 0, 0, 0, 0, crc2, len(p2), len(p2), 11, 0) + b"raid/ok.bin" + p2
    (fix_dir / "bad_disk_count.zip").write_bytes(lfh_std + cd_ok + struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, 2, 1, len(cd_ok), len(lfh_std), 0))

    # MEDIUM-1f: Central Directory trailing junk
    cd_junk = cd_ok + b"JUNK"
    (fix_dir / "cd_trailing.zip").write_bytes(lfh_std + cd_junk + struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, 1, 1, len(cd_junk), len(lfh_std), 0))

    # MEDIUM-2a: Incomplete dynamic Huffman code-length tree (cl_tree has only 1 symbol of len 2 -> left > 0)
    # bfinal=1, btype=2 (dynamic), hlit=0, hdist=0, hclen=0 (4 code lengths), clens=[2,0,0,0]
    bits = 1 | (2 << 1) | (0 << 3) | (0 << 8) | (0 << 13) | (2 << 17)
    inc_stream = bits.to_bytes(4, "little")
    (fix_dir / "deflate_incomplete.zip").write_bytes(
        make_raw_zip([("raid/a.bin", inc_stream, 1, ok_crc, 8, 0o100644 << 16, 3 << 8)])
    )

    # MEDIUM-2b: Valid deflate stream with 2 extra trailing bytes appended
    trail_stream = deflate_raw(b"x") + b"\xde\xad"
    (fix_dir / "deflate_trailing.zip").write_bytes(
        make_raw_zip([("raid/a.bin", trail_stream, 1, ok_crc, 8, 0o100644 << 16, 3 << 8)])
    )

    return p_valid.read_bytes()


def start_https_server(key: Path, crt: Path, mode: str, valid_zip: bytes, seen: list):
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            assert "Authorization" not in self.headers, "Unexpected Authorization header!"
            assert "Cookie" not in self.headers, "Unexpected Cookie header!"
            seen.append((mode, self.path))
            if mode == "timeout":
                time.sleep(3.5)
                return
            if mode == "204":
                self.send_response(204)
                self.end_headers()
                return
            if mode == "404":
                self.send_response(404)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            if mode == "corrupt":
                body = b"PK\x03\x04not-a-valid-zip"
                self.send_response(200)
                self.send_header("Content-Type", "application/zip")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            assert self.path in ("/api/bcat/01008f6008c5e000", "/api/bcat/0100a3d008c5c000"), f"Unexpected path {self.path}"
            self.send_response(200)
            self.send_header("Content-Type", "application/zip")
            self.send_header("Content-Length", str(len(valid_zip)))
            self.end_headers()
            self.wfile.write(valid_zip)

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(certfile=str(crt), keyfile=str(key))
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    th = threading.Thread(target=srv.serve_forever, daemon=True)
    th.start()
    return srv, srv.server_address[1]


def start_raw_tls_server(key: Path, crt: Path, responses: list):
    """Serves raw HTTP/1.1 byte sequences over TLS for strict framing tests (HIGH-3)."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("127.0.0.1", 0))
    sock.listen(16)
    port = sock.getsockname()[1]
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(certfile=str(crt), keyfile=str(key))
    stop_ev = threading.Event()
    idx = [0]

    def loop():
        sock.settimeout(0.2)
        while not stop_ev.is_set():
            try:
                conn, _ = sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                with ctx.wrap_socket(conn, server_side=True) as tls:
                    tls.settimeout(2.0)
                    tls.recv(4096)
                    resp = responses[idx[0] % len(responses)]
                    idx[0] += 1
                    tls.sendall(resp)
            except Exception:
                pass
        sock.close()

    th = threading.Thread(target=loop, daemon=True)
    th.start()
    return stop_ev, port


def main():
    cc = os.environ.get("CC")
    if not cc:
        zig = ROOT / "build" / "zig" / "zig"
        cc = f"{zig} cc" if zig.exists() else "clang"

    with tempfile.TemporaryDirectory() as td_s:
        td = Path(td_s).resolve()
        fix_dir = td / "fixtures"
        work_dir = td / "work"
        fix_dir.mkdir()
        work_dir.mkdir()

        valid_zip = build_fixtures(fix_dir)
        k_ok, c_ok = gen_cert(td, "trusted")
        k_bad, c_bad = gen_cert(td, "untrusted")

        seen = []
        servers = []
        ports = {}
        for mode, (k, c) in [
            ("valid", (k_ok, c_ok)),
            ("204", (k_ok, c_ok)),
            ("404", (k_ok, c_ok)),
            ("untrusted", (k_bad, c_bad)),
            ("timeout", (k_ok, c_ok)),
            ("corrupt", (k_ok, c_ok)),
        ]:
            s, p = start_https_server(k, c, mode, valid_zip, seen)
            servers.append(s)
            ports[mode] = p

        # 10 malformed HTTP responses for HIGH-3 + A2-INFO-1
        bad_http = [
            b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n0\r\n\r\n",  # 1. TE + CL
            b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\nContent-Length: 4\r\n\r\n1234",               # 2. duplicate CL
            b"HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\nContent-Length: 4\r\n\r\n1234",          # 3. unsupported TE
            b"HTTP/1.1 200 OK\r\nContent-Length: 4 garbage\r\n\r\n1234",                             # 4. CL trailing garbage
            b"HTTP/1.1 200 OK\r\nContent-Length: -5\r\n\r\n1234",                                    # 5. negative CL
            b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\n1234\r\n0\r\n",              # 6. truncated chunked end
            b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\n1234\r\n0\r\n\r\nEXTRA",     # 7. trailing after chunked
            b"HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999999\r\n\r\n1234",               # 8. CL > UINT64_MAX
            b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",  # 9. dup TE
            b"HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n1234",                                    # 10. truncated CL body
        ]
        stop_bad, port_http_bad = start_raw_tls_server(k_ok, c_ok, bad_http)

        # Valid chunked HTTP 200 response carrying valid_zip
        mid = len(valid_zip) // 2
        chk_body = (
            f"{mid:x}\r\n".encode() + valid_zip[:mid] + b"\r\n"
            + f"{len(valid_zip) - mid:x}\r\n".encode() + valid_zip[mid:] + b"\r\n0\r\n\r\n"
        )
        stop_chk, port_chunked_ok = start_raw_tls_server(
            k_ok, c_ok, [b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" + chk_body]
        )

        is_win = os.name == "nt"
        exe = td / ("test_nextendo_bcat.exe" if is_win else "test_nextendo_bcat")
        srcs = [
            "runtime/ipc.c",
            "runtime/services/net_common.c",
            "runtime/services/nextendo_experiment.c",
            "runtime/services/bcat.c",
            "runtime/services/nextendo_bcat.c",
            "tools/test_nextendo_bcat.c",
        ]
        extra_cflags = shlex.split(os.environ.get("EXTRA_CFLAGS", ""))
        extra_ldflags = []
        if is_win:
            extra_cflags.extend(["-DWIN32_LEAN_AND_MEAN", "-DNOMINMAX"])
            extra_ldflags.append("-lws2_32")
        else:
            for ossl_dir in ("/opt/homebrew/opt/openssl@3", "/usr/local/opt/openssl@3"):
                if Path(ossl_dir).is_dir():
                    extra_cflags.append(f"-I{ossl_dir}/include")
                    extra_ldflags.extend([f"-L{ossl_dir}/lib", f"-Wl,-rpath,{ossl_dir}/lib"])
                    break
        cmd = (
            shlex.split(cc)
            + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Iruntime", "-DHAVE_OPENSSL", "-DNEXTENDO_BCAT_TESTING"]
            + extra_cflags
            + srcs
            + ["-o", str(exe)]
            + extra_ldflags
            + ["-lpthread", "-lssl", "-lcrypto"]
        )
        subprocess.run(cmd, cwd=ROOT, check=True)
        try:
            subprocess.run(
                [
                    str(exe),
                    str(ports["valid"]),
                    str(ports["204"]),
                    str(ports["404"]),
                    str(ports["untrusted"]),
                    str(ports["timeout"]),
                    str(ports["corrupt"]),
                    str(port_http_bad),
                    str(port_chunked_ok),
                    str(c_ok),
                    str(fix_dir),
                    str(work_dir),
                ],
                cwd=ROOT,
                check=True,
            )
        finally:
            stop_bad.set()
            stop_chk.set()
            for s in servers:
                s.shutdown()

        valid_paths = [p for m, p in seen if m == "valid"]
        assert "/api/bcat/01008f6008c5e000" in valid_paths and "/api/bcat/0100a3d008c5c000" in valid_paths, (
            f"Unexpected valid requests: {valid_paths}"
        )
        assert all(p in ("/api/bcat/01008f6008c5e000", "/api/bcat/0100a3d008c5c000") for p in valid_paths)
        print(f"[test] HTTPS loopback server observed expected requests ({len(valid_paths)} total): {valid_paths}")


if __name__ == "__main__":
    main()
