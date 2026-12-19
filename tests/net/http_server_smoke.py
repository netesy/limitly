#!/usr/bin/env python3
"""Drive tests/net/http_server_smoke.lm: a slow-trickle request must not
head-of-line block later requests under concurrent_serve."""

import os
import socket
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
SMOKE = ROOT / "tests" / "net" / "http_server_smoke.lm"
HOST, PORT = "127.0.0.1", 18765
TRICKLE_SECONDS = 1.0
FAST_LIMIT_SECONDS = 0.8


def read_status(s: socket.socket) -> bytes:
    data = b""
    s.settimeout(10)
    while b"\r\n\r\n" not in data:
        chunk = s.recv(4096)
        if not chunk:
            break
        data += chunk
    return data.split(b"\r\n", 1)[0]


def slow_request() -> None:
    s = socket.create_connection((HOST, PORT), timeout=10)
    s.sendall(b"GET /slow HTTP/1.1\r\nHost: x\r\n")
    time.sleep(TRICKLE_SECONDS)
    s.sendall(b"\r\n")
    print("slow ->", read_status(s))
    s.close()


def fast_request(name: str, results: dict) -> None:
    t0 = time.monotonic()
    s = socket.create_connection((HOST, PORT), timeout=10)
    s.sendall(f"GET /{name} HTTP/1.1\r\nHost: x\r\n\r\n".encode())
    status = read_status(s)
    results[name] = (time.monotonic() - t0, status)
    s.close()


def main() -> int:
    proc = subprocess.Popen(
        [str(COMPILER), "run", str(SMOKE)],
        cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, bufsize=1)
    try:
        deadline = time.monotonic() + 20
        ready = False
        while time.monotonic() < deadline:
            line = proc.stdout.readline()
            if not line:
                break
            sys.stdout.write(f"[server] {line}")
            sys.stdout.flush()
            if "HTTP_REACTOR_READY" in line:
                ready = True
                break
        if not ready:
            print("server did not become ready", file=sys.stderr)
            return 1

        slow = threading.Thread(target=slow_request)
        slow.start()
        time.sleep(0.15)  # let the slow request win the first accept

        results = {}
        threads = [
            threading.Thread(target=fast_request, args=(f"f{i}", results))
            for i in range(3)
        ]
        for t in threads:
            t.start()
        for t in threads:
            t.join(timeout=15)
        slow.join(timeout=15)

        for name in ("f0", "f1", "f2"):
            if name not in results:
                print(f"FAIL: no response for {name}", file=sys.stderr)
                return 1
            dt, status = results[name]
            if b" 501 " not in status and b" 200 " not in status:
                print(f"FAIL: bad status {status!r}", file=sys.stderr)
                return 1
            print(f"OK {name}: {status.decode(errors='replace')} "
                  f"in {dt * 1000:.0f}ms")
            if dt > FAST_LIMIT_SECONDS:
                print(f"FAIL: {name} blocked behind slow request "
                      f"({dt:.2f}s)", file=sys.stderr)
                return 1
        print("PASS: concurrent HTTP serve (fast requests not blocked "
              "by trickling client)")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
