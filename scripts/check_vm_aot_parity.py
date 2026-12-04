#!/usr/bin/env python3
"""
VM vs AOT Parity Gate for UI, GUI, D3, and Game tests.

Runs each target test under both the Lymar VM (`bin/lymar <file>`) and
the Fyra/AOT compiler (`bin/lymar build <file> -o <exe>`), verifying that
both exit cleanly with code 0 and produce identical stdout output.
"""

import argparse
import hashlib
import os
import pathlib
import shutil
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
LYMAR = ROOT / ("bin/lymar.exe" if os.name == "nt" else "bin/lymar")
TMP_DIR = ROOT / ".cache" / "parity_tmp"

DEFAULT_TARGETS = [
    ("ui", "tests/ui_containers.lm"),
    ("ui", "tests/ui_component_skeleton.lm"),
    ("graphics", "tests/graphics_triangle_test.lm"),
    ("gui", "tests/scroll_clipping_pixel_test.lm"),
    ("gg", "tests/std_gg_smoke.lm"),
    ("d3", "tests/d3_phase2_test.lm"),
    ("d3", "tests/d3_gpu_test.lm"),
    ("game", "tests/game/test_showcase_headless.lm"),
    ("strings", "tests/expressions/string_comparison.lm"),
    ("iterator", "tests/iterator_staged_parity_test.lm"),
    ("staged", "tests/staged/nested_self_call_test.lm"),
    ("equatable", "tests/stdlib/equatable_value_test.lm"),
    ("collections", "tests/collections_typed_iterator_parity_test.lm"),
    ("ffi", "tests/ffi_typed_buffer_parity_test.lm"),
    ("ffi", "tests/stdlib/native_buffer_bounds_test.lm"),
    ("net", "tests/stdlib/wss_compile_smoke_test.lm"),
    ("widget", "tests/widget_skin_parity_test.lm"),
    ("aot", "tests/aot_four_frame_params_test.lm"),
    ("aot", "tests/aot_frame_return_value_test.lm"),
    ("aot", "tests/aot_nested_frame_return_arg_test.lm"),
    ("aot", "tests/aot_large_method_frame_return_test.lm"),
    ("match", "tests/optional_match_order_parity_test.lm"),
    ("aot", "tests/aot_dict_param_iter_parity_test.lm"),
    ("collections", "tests/aot_collections_roundtrip_parity_test.lm"),
    ("closures", "tests/aot_closures_and_optional_fields_parity_test.lm"),
    ("vm", "tests/vm_list_literal_arg_borrow_test.lm"),
    ("concurrency", "tests/aot_concurrency_param_r0_parity_test.lm"),
    ("concurrency", "tests/aot_concurrent_channel_stress_parity_test.lm"),
    ("concurrency", "tests/concurrency/channel_blocking.lm"),
    ("ffi", "tests/aot_loop_foreign_call_global_parity_test.lm"),
]


def normalize_output(text: str) -> str:
    lines = [line.rstrip() for line in text.replace("\r\n", "\n").split("\n")]
    while lines and lines[-1] == "":
        lines.pop()
    return "\n".join(lines)


def file_sha256(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def run_cmd(cmd, timeout_s: int):
    t0 = time.perf_counter()
    proc = subprocess.run(
        cmd,
        cwd=str(ROOT),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout_s,
    )
    elapsed = time.perf_counter() - t0
    return proc.returncode, proc.stdout, proc.stderr, elapsed


def check_target(category: str, rel_path: str, timeout_s: int, verbose: bool) -> bool:
    src = ROOT / rel_path
    if not src.exists():
        print(f"[SKIP] ({category}) missing file: {rel_path}")
        return True

    stem = rel_path.replace("/", "_").replace("\\", "_").removesuffix(".lm")
    exe_name = f"{stem}_aot.exe" if os.name == "nt" else f"{stem}_aot"
    exe_path = TMP_DIR / exe_name

    # 1. Run under VM
    vm_rc, vm_out, vm_err, vm_dt = run_cmd([str(LYMAR), str(src)], timeout_s)

    # 2. Build & run under AOT
    build_rc, build_out, build_err, build_dt = run_cmd(
        [str(LYMAR), "build", str(src), "-o", str(exe_path)], timeout_s
    )
    if build_rc != 0:
        print(f"[FAIL] ({category}) {rel_path}: AOT build failed (rc={build_rc})")
        if build_err.strip():
            print(build_err.strip())
        return False

    aot_rc, aot_out, aot_err, aot_dt = run_cmd([str(exe_path)], timeout_s)

    vm_norm = normalize_output(vm_out)
    aot_norm = normalize_output(aot_out)

    ok = (vm_rc == 0) and (aot_rc == 0) and (vm_norm == aot_norm)
    if ok:
        print(
            f"[PASS] ({category}) {rel_path} "
            f"(vm={vm_dt:.2f}s, build={build_dt:.2f}s, aot={aot_dt:.2f}s)"
        )
        if verbose and vm_norm:
            print("  output:", vm_norm.splitlines()[0][:100])
        return True

    print(f"[FAIL] ({category}) {rel_path}: VM/AOT divergence")
    print(f"  VM  rc={vm_rc}, AOT rc={aot_rc}")
    if vm_rc != 0 and vm_err.strip():
        print("  VM  stderr:", vm_err.strip()[:400])
    if aot_rc != 0 and aot_err.strip():
        print("  AOT stderr:", aot_err.strip()[:400])
    if vm_norm != aot_norm:
        vm_lines = vm_norm.splitlines()
        aot_lines = aot_norm.splitlines()
        print(f"  stdout differs (VM {len(vm_lines)} lines vs AOT {len(aot_lines)} lines)")
        for idx in range(max(len(vm_lines), len(aot_lines))):
            v = vm_lines[idx] if idx < len(vm_lines) else "<EOF>"
            a = aot_lines[idx] if idx < len(aot_lines) else "<EOF>"
            if v != a:
                print(f"  first diff at line {idx + 1}:")
                print(f"    VM : {v}")
                print(f"    AOT: {a}")
                break
    return False


def main() -> int:
    parser = argparse.ArgumentParser(description="Check VM vs AOT parity.")
    parser.add_argument("--timeout", type=int, default=60, help="Per-command timeout in seconds.")
    parser.add_argument("--verbose", action="store_true", help="Print sample output.")
    parser.add_argument("--keep-tmp", action="store_true", help="Keep compiled AOT binaries.")
    args = parser.parse_args()

    if not LYMAR.exists():
        print(f"Error: compiler binary not found at {LYMAR}", file=sys.stderr)
        return 2

    TMP_DIR.mkdir(parents=True, exist_ok=True)
    passed = 0
    failed = 0
    try:
        for cat, rel in DEFAULT_TARGETS:
            if check_target(cat, rel, args.timeout, args.verbose):
                passed += 1
            else:
                failed += 1
    finally:
        if not args.keep_tmp and TMP_DIR.exists():
            shutil.rmtree(TMP_DIR, ignore_errors=True)

    print(f"\nVM/AOT Parity Summary: {passed} passed, {failed} failed")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
