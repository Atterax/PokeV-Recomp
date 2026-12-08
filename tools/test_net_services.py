#!/usr/bin/env python3
"""Compile and run standalone HLE network service tests (offline state, BSD TCP/UDP, DNS/NSD, TLS)."""
import os
import shlex
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def start_tls_server(cert_file: Path, key_file: Path):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(certfile=str(cert_file), keyfile=str(key_file))
    ctx.set_alpn_protocols(["h2", "http/1.1"])

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(8)
    port = srv.getsockname()[1]

    def serve():
        for _ in range(3):
            try:
                conn, _ = srv.accept()
            except OSError:
                break
            try:
                with ctx.wrap_socket(conn, server_side=True) as tls:
                    data = tls.recv(64)
                    if data == b"ping\n":
                        tls.sendall(b"pong\n")
            except ssl.SSLError:
                pass
            except OSError:
                pass
            finally:
                try:
                    conn.close()
                except OSError:
                    pass
        srv.close()

    t = threading.Thread(target=serve, daemon=True)
    t.start()
    return port, t


def main():
    cc = os.environ.get("CC")
    if not cc:
        zig = ROOT / "build" / "zig" / "zig"
        cc = f"{zig} cc" if zig.exists() else "clang"

    sdl_cflags = [f"-I{ROOT / 'build/linux/x86_64/deps/include'}"]
    sdl_ldflags = [
        f"-L{ROOT / 'build/linux/x86_64/deps/lib'}",
        f"-Wl,-rpath,{ROOT / 'build/linux/x86_64/deps/lib'}",
        "-lSDL3",
    ]

    has_ssl = subprocess.run(["pkg-config", "--exists", "openssl"], check=False).returncode == 0
    ssl_cflags = ["-DHAVE_OPENSSL"] if has_ssl else []
    ssl_ldflags = ["-lssl", "-lcrypto"] if has_ssl else []

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        exe = td_path / "test_net_services"
        srcs = [
            "runtime/ipc.c",
            "runtime/diag.c",  # (pure: am.c's rate-limited unhandled-command log)
            "runtime/settings.c",
            "runtime/cosmetic_colour.c",
            "runtime/services/net_common.c",
            "runtime/services/nifm.c",
            "runtime/services/bsd.c",
            "runtime/services/sfdnsres.c",
            "runtime/services/nsd.c",
            "runtime/services/ntc.c",
            "runtime/services/ssl.c",
            "runtime/services/acc.c",
            "runtime/services/nextendo_id_token.c",
            "runtime/services/nextendo_auth.c",
            "runtime/services/nextendo_experiment.c",
            "runtime/services/nextendo_grpc_roots.c",
            "runtime/services/tls_peek.c",
            "runtime/services/am.c",
            "runtime/services/bcat.c",
            "runtime/services/ldn.c",
            "runtime/services/misc.c",
            "tools/test_net_services.c",
        ]
        cmd = (
            shlex.split(cc)
            + ["-std=gnu11", "-Wall", "-Wextra", "-Iruntime", "-DNEXTENDO_AUTH_TESTING"]
            + sdl_cflags
            + ssl_cflags
            + srcs
            + ["-o", str(exe), "-lm", "-lpthread"]
            + sdl_ldflags
            + ssl_ldflags
        )
        subprocess.run(cmd, cwd=ROOT, check=True)

        args = [str(exe)]
        tls_thread = None
        if has_ssl:
            cert = td_path / "cert.pem"
            key = td_path / "key.pem"
            subprocess.run(
                [
                    "openssl", "req", "-x509", "-newkey", "rsa:2048",
                    "-keyout", str(key), "-out", str(cert),
                    "-days", "1", "-nodes", "-subj", "/CN=127.0.0.1",
                    "-addext", "subjectAltName=IP:127.0.0.1,DNS:localhost",
                ],
                check=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            port, tls_thread = start_tls_server(cert, key)
            args.extend([str(port), str(cert)])

        subprocess.run(args, cwd=ROOT, check=True)
        if tls_thread:
            tls_thread.join(timeout=2)


if __name__ == "__main__":
    main()
