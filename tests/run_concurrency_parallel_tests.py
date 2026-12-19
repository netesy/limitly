#!/usr/bin/env python3
"""Run only the concurrency and parallel Lymar tests."""

import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
COMPILER = Path(os.environ.get(
    "LYMAR_EXECUTABLE",
    ROOT / "bin" / ("lymar.exe" if os.name == "nt" else "lymar"),
))
TIMEOUT_SECONDS = 30

TESTS = sorted((ROOT / "tests" / "concurrency").glob("*.lm"))
TESTS += [
    ROOT / "tests" / "parallel_purity_test.lm",
    ROOT / "tests" / "parallel_purity_method_regression_test.lm",
]
NEGATIVE_TESTS = sorted(
    (ROOT / "tests" / "negative" / "concurrency").glob("*.lm")
)

# Gate-3 networking migration checks: reactor/strip substrate, lease unwind,
# and the concurrent TCP accept path. http_server_smoke.lm is excluded because
# it serves until killed and needs an external client.
NET_TESTS = [
    ROOT / "tests" / "net" / "reactor_strip_test.lm",
    ROOT / "tests" / "net" / "lease_unwind_test.lm",
    ROOT / "tests" / "net" / "network_lease_test.lm",
    ROOT / "tests" / "net" / "concurrent_tcp_envelope_test.lm",
    ROOT / "tests" / "net" / "socket_bind_test.lm",
]

# Serve-forever smoke programs need an external client; Python drivers
# spawn the .lm server, drive real socket/WebSocket clients, and assert
# concurrent behavior before terminating it.
SMOKE_DRIVERS = [
    ROOT / "tests" / "net" / "http_server_smoke.py",
    ROOT / "tests" / "net" / "wss_server_smoke.py",
]


def main():
    if not COMPILER.is_file():
        print(f"Compiler not found: {COMPILER}", file=sys.stderr)
        return 2

    failed = []
    for test in TESTS:
        try:
            result = subprocess.run(
                [str(COMPILER), "run", str(test)],
                cwd=ROOT,
                capture_output=True,
                text=True,
                timeout=TIMEOUT_SECONDS,
            )
        except subprocess.TimeoutExpired:
            failed.append((test, "timed out"))
            print(f"TIMEOUT {test.relative_to(ROOT)}")
            continue

        if result.returncode:
            failed.append((test, f"exit {result.returncode}"))
            print(f"FAIL {test.relative_to(ROOT)}")
            if result.stdout:
                print(result.stdout, end="")
            if result.stderr:
                print(result.stderr, end="", file=sys.stderr)
        else:
            print(f"PASS {test.relative_to(ROOT)}")

    for test in NEGATIVE_TESTS:
        try:
            result = subprocess.run(
                [str(COMPILER), "run", str(test)],
                cwd=ROOT,
                capture_output=True,
                text=True,
                timeout=TIMEOUT_SECONDS,
            )
        except subprocess.TimeoutExpired:
            failed.append((test, "timed out"))
            print(f"TIMEOUT {test.relative_to(ROOT)}")
            continue

        if result.returncode == 0:
            failed.append((test, "unexpectedly accepted"))
            print(f"FAIL {test.relative_to(ROOT)}: expected rejection")
        else:
            print(f"PASS rejected {test.relative_to(ROOT)}")

    for test in NET_TESTS:
        try:
            result = subprocess.run(
                [str(COMPILER), "run", str(test)],
                cwd=ROOT,
                capture_output=True,
                text=True,
                timeout=TIMEOUT_SECONDS,
            )
        except subprocess.TimeoutExpired:
            failed.append((test, "timed out"))
            print(f"TIMEOUT {test.relative_to(ROOT)}")
            continue

        if result.returncode:
            failed.append((test, f"exit {result.returncode}"))
            print(f"FAIL {test.relative_to(ROOT)}")
            if result.stdout:
                print(result.stdout, end="")
            if result.stderr:
                print(result.stderr, end="", file=sys.stderr)
        else:
            print(f"PASS {test.relative_to(ROOT)}")

    for driver in SMOKE_DRIVERS:
        try:
            result = subprocess.run(
                [sys.executable, str(driver)],
                cwd=ROOT,
                capture_output=True,
                text=True,
                timeout=TIMEOUT_SECONDS * 2,
            )
        except subprocess.TimeoutExpired:
            failed.append((driver, "timed out"))
            print(f"TIMEOUT {driver.relative_to(ROOT)}")
            continue

        if result.returncode:
            failed.append((driver, f"exit {result.returncode}"))
            print(f"FAIL {driver.relative_to(ROOT)}")
            if result.stdout:
                print(result.stdout, end="")
            if result.stderr:
                print(result.stderr, end="", file=sys.stderr)
        else:
            print(f"PASS {driver.relative_to(ROOT)}")

    passed = (len(TESTS) + len(NEGATIVE_TESTS) + len(NET_TESTS) +
              len(SMOKE_DRIVERS) - len(failed))
    print(f"\n{passed} passed, {len(failed)} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
