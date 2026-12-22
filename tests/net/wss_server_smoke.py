#!/usr/bin/env python3
"""Drive tests/net/wss_server_smoke.lm: two simultaneous WebSocket clients
must both be echoed back in parallel (each handler sleeps 600ms, so serial
handling would space the echoes ~600ms apart)."""

import base64
import hashlib
import os
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
COMPILER = Path(os.environ.get(
    "LYMAR_EXECUTABLE",
    ROOT / "bin" / ("lymar.exe" if os.name == "nt" else "lymar"),
))
SMOKE = ROOT / "tests" / "net" / "wss_server_smoke.lm"
HOST, PORT = "127.0.0.1", 18766
ECHO_SPACING_MS = 600
PARALLEL_THRESHOLD_MS = 500

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def ws_connect() -> socket.socket:
    s = socket.create_connection((HOST, PORT), timeout=10)
    key = base64.b64encode(os.urandom(16)).decode()
    req = (
        "GET / HTTP/1.1\r\n"
        f"Host: {HOST}:{PORT}\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n"
    )
    s.sendall(req.encode())
    resp = b""
    while b"\r\n\r\n" not in resp:
        chunk = s.recv(4096)
        if not chunk:
            raise RuntimeError("handshake closed")
        resp += chunk
    head, _, rest = resp.partition(b"\r\n\r\n")
    if b" 101 " not in head.split(b"\r\n", 1)[0]:
        raise RuntimeError(f"bad handshake: {head!r}")
    accept = base64.b64encode(
        hashlib.sha1((key + GUID).encode()).digest()).decode()
    if f"Sec-WebSocket-Accept: {accept}".encode() not in head:
        raise RuntimeError(f"bad accept key: {head!r}")
    return s


def ws_send_text(s: socket.socket, text: str) -> None:
    payload = text.encode()
    mask = os.urandom(4)
    header = bytearray([0x81])
    n = len(payload)
    if n < 126:
        header.append(0x80 | n)
    elif n < 65536:
        header.append(0x80 | 126)
        header += struct.pack(">H", n)
    else:
        header.append(0x80 | 127)
        header += struct.pack(">Q", n)
    masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
    s.sendall(bytes(header) + mask + masked)


def ws_recv_frame(s: socket.socket, buf: bytearray) -> str:
    while len(buf) < 2:
        chunk = s.recv(4096)
        if not chunk:
            raise RuntimeError("closed")
        buf += chunk
    b1, b2 = buf[0], buf[1]
    opcode = b1 & 0x0F
    masked = b2 & 0x80
    ln = b2 & 0x7F
    idx = 2
    if ln == 126:
        while len(buf) < idx + 2:
            buf += s.recv(4096)
        ln = struct.unpack(">H", buf[idx:idx + 2])[0]
        idx += 2
    elif ln == 127:
        while len(buf) < idx + 8:
            buf += s.recv(4096)
        ln = struct.unpack(">Q", buf[idx:idx + 8])[0]
        idx += 8
    mask = b""
    if masked:
        while len(buf) < idx + 4:
            buf += s.recv(4096)
        mask = bytes(buf[idx:idx + 4])
        idx += 4
    while len(buf) < idx + ln:
        chunk = s.recv(4096)
        if not chunk:
            raise RuntimeError("closed mid-frame")
        buf += chunk
    payload = bytes(buf[idx:idx + ln])
    if masked:
        payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
    del buf[:idx + ln]
    if opcode == 0x8:
        raise RuntimeError("close frame")
    if opcode == 0x9:  # ping -> skip (server pongs automatically)
        return ws_recv_frame(s, buf)
    return payload.decode()


def client_roundtrip(name: str, results: dict) -> None:
    t0 = time.monotonic()
    s = ws_connect()
    ws_send_text(s, name)
    buf = bytearray()
    s.settimeout(15)
    msg = ws_recv_frame(s, buf)
    results[name] = (time.monotonic() - t0, msg)
    s.close()


def main() -> int:
    proc = subprocess.Popen(
        [str(COMPILER), "run", str(SMOKE)],
        cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, bufsize=1)
    try:
        # Wait for the listener to come up.
        deadline = time.monotonic() + 20
        ready = False
        while time.monotonic() < deadline:
            line = proc.stdout.readline()
            if not line:
                break
            sys.stdout.write(f"[server] {line}")
            sys.stdout.flush()
            if "WSS_READY" in line:
                ready = True
                break
        if not ready:
            print("server did not become ready", file=sys.stderr)
            return 1

        results = {}
        threads = [
            threading.Thread(target=client_roundtrip, args=(n, results))
            for n in ("hello-1", "hello-2")
        ]
        start = time.monotonic()
        for t in threads:
            t.start()
        for t in threads:
            t.join(timeout=20)
        elapsed = (time.monotonic() - start) * 1000

        for name in ("hello-1", "hello-2"):
            if name not in results:
                print(f"FAIL: no echo for {name}", file=sys.stderr)
                return 1
            dt, msg = results[name]
            if msg != f"echo:{name}":
                print(f"FAIL: bad echo {msg!r}", file=sys.stderr)
                return 1
            print(f"OK {name}: echo in {dt * 1000:.0f}ms")

        # Both handlers sleep ECHO_SPACING_MS; parallel handling means
        # total wall time for both echoes is ~spacing, serial ~2x spacing.
        if elapsed > ECHO_SPACING_MS + PARALLEL_THRESHOLD_MS:
            print(f"FAIL: echoes serialized ({elapsed:.0f}ms > "
                  f"{ECHO_SPACING_MS + PARALLEL_THRESHOLD_MS}ms)",
                  file=sys.stderr)
            return 1
        print(f"PASS: concurrent WSS serve ({elapsed:.0f}ms for two "
              f"{ECHO_SPACING_MS}ms handlers)")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
