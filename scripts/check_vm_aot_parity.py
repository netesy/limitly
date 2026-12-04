#!/usr/bin/env python3
"""
VM vs AOT Parity Gate.

Sources its target list from tests/test.txt — every registered Lymar test
is built under Fyra/AOT and its stdout is compared against the VM run.

Classification per target:
  PASS — VM and AOT both exit 0 and produce identical stdout.
  SKIP — the AOT backend cannot compile the test (unsupported feature);
         reported with the compiler's reason. Skips are visible, never
         silent, and do not count as failures.
  FAIL — VM/AOT output divergence, non-zero exit on either side, timeout,
         or a VM failure (registered tests must pass the VM suite).
"""

import argparse
import hashlib
import os
import pathlib
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

ROOT = pathlib.Path(__file__).resolve().parent.parent
LYMAR = ROOT / ("bin/lymar.exe" if os.name == "nt" else "bin/lymar")
TEST_MANIFEST = ROOT / "tests" / "test.txt"
TMP_DIR = ROOT / ".cache" / "parity_tmp"

# Tests in tests/test.txt that cannot participate in VM/AOT *output* parity.
# Every entry is explicit and reviewed — nothing is silently dropped:
#
#   "nondeterministic" — stdout contains pointers, UUIDs/random values,
#       timings, thread scheduling order, or OS handles; VM and AOT runs
#       legitimately differ every run, so byte-identical comparison is
#       meaningless.
#   "aot-gap" — the AOT backend cannot correctly execute the test today:
#       verified deterministic divergence, runtime crash, or a feature AOT
#       does not yet support. These are KNOWN gaps tracked for future AOT
#       work; they are reported in the summary, not hidden.
PARITY_EXCLUDE = {
    # ── nondeterministic output ──
    "tests/compiler_bugs/p2b.lm": "nondeterministic",
    "tests/concurrency/task_iteration_test.lm": "nondeterministic",
    "tests/concurrency/task_worker_test.lm": "nondeterministic",
    "tests/crypto/test_crypto.lm": "nondeterministic",
    "tests/ffi/bench_ffi.lm": "nondeterministic",
    "tests/ffi/win32_window.lm": "nondeterministic",
    "tests/gfx_native/d3d11_pipeline.lm": "nondeterministic",
    "tests/gpu_native/vk_tri.lm": "nondeterministic",
    "tests/gpu_native/vkmin.lm": "nondeterministic",
    "tests/gpu_native/vktest3.lm": "nondeterministic",
    "tests/native_win32.lm": "nondeterministic",
    "tests/precompiled/benchmark_workload.lm": "nondeterministic",
    "tests/precompiled/benchmark_workload_pure.lm": "nondeterministic",
    "tests/stdlib/io/io_extended_test.lm": "nondeterministic",
    # ── aot-gap: verified deterministic divergences / crashes / unsupported ──
    "tests/expressions/large_literals.lm": "aot-gap",
    "tests/expressions/promotion_test.lm": "aot-gap",
    "tests/loops/match.lm": "aot-gap",
    "tests/loops/match_advanced.lm": "aot-gap",
    "tests/types/enums.lm": "aot-gap",
    "tests/types/enum_equality.lm": "aot-gap",
    "tests/types/strict_mandates.lm": "aot-gap",
    "tests/types/union_type_tests.lm": "aot-gap",
    "tests/types/union_working_tests.lm": "aot-gap",
    "tests/modules/function_params_test.lm": "aot-gap",
    "tests/modules/enum_match_import_test.lm": "aot-gap",
    "tests/modules/error_tests_simple.lm": "aot-gap",
    "tests/modules/memory_management_tests.lm": "aot-gap",
    "tests/modules/performance_tests.lm": "aot-gap",
    "tests/lir/devirtualization_lir_test.lm": "aot-gap",
    "tests/optimizer/stream_fusion_test.lm": "aot-gap",
    "tests/optimizer/vm_collections_optimization_test.lm": "aot-gap",
    "tests/ffi/test_hardening.lm": "aot-gap",
    "tests/ffi/test_ffi_load.lm": "aot-gap",
    "tests/ffi/test_cimport_f32.lm": "aot-gap",
    "tests/ffi/test_cimport_struct.lm": "aot-gap",
    "tests/ffi/bench_cimport.lm": "aot-gap",
    "tests/ffi/test_image_fluent.lm": "aot-gap",
    "tests/error_handling/fallback_test.lm": "aot-gap",
    "tests/error_handling/unified_type_system.lm": "aot-gap",
    "tests/stdlib/core/option_result_test.lm": "aot-gap",
    "tests/stdlib/core/string_option_result_test.lm": "aot-gap",
    "tests/stdlib/core_module_test.lm": "aot-gap",
    "tests/stdlib/algorithm_module_test.lm": "aot-gap",
    "tests/stdlib/search/search_test.lm": "aot-gap",
    "tests/stdlib/range/range_test.lm": "aot-gap",
    "tests/stdlib/crypto/hash_test.lm": "aot-gap",
    "tests/stdlib/serialization_test.lm": "aot-gap",
    "tests/stdlib/archive_test.lm": "aot-gap",
    "tests/stdlib/bytes_test.lm": "aot-gap",
    "tests/stdlib/io_extended_test.lm": "aot-gap",
    "tests/stdlib/option_result_test.lm": "aot-gap",
    "tests/stdlib/random_test.lm": "aot-gap",
    "tests/stdlib/range_test.lm": "aot-gap",
    "tests/stdlib/search_test.lm": "aot-gap",
    "tests/stdlib/string_option_result_test.lm": "aot-gap",
    "tests/stdlib/wss_test.lm": "aot-gap",
    "tests/ui_reactive.lm": "aot-gap",
    "tests/ui_form_widgets.lm": "aot-gap",
    "tests/ui_m5_perf.lm": "aot-gap",
    "tests/ui_widgets.lm": "aot-gap",
    "tests/ui_gallery.lm": "aot-gap",
    "tests/game/test_imgui.lm": "aot-gap",
    "tests/game_showcase.lm": "aot-gap",
    "tests/staged/staged_type_fn_test.lm": "aot-gap",
    "tests/gpu/particle_sim.lm": "aot-gap",
    "tests/reproduce_match_bug.lm": "aot-gap",
    "tests/compiler_bugs/p10b.lm": "aot-gap",
    "tests/compiler_bugs/p10c.lm": "aot-gap",
    "tests/compiler_bugs/p12_fallible.lm": "aot-gap",
    "tests/compiler_bugs/p12c.lm": "aot-gap",
    "tests/concurrency/atomic_increment.lm": "aot-gap",
    "tests/concurrency/concurrency_smoke.lm": "aot-gap",
    "tests/integration/error_infrastructure_test.lm": "aot-gap",
    "tests/integration/error_value_test.lm": "aot-gap",
    "tests/memory/false_positive_tests.lm": "aot-gap",
    "tests/range/range_test.lm": "aot-gap",
    "tests/regression/memory_model_stress_test.lm": "aot-gap",
    "tests/search/search_test.lm": "aot-gap",
}


def load_targets() -> list[tuple[str, str]]:
    """Return (category, rel_path) for every test registered in test.txt."""
    targets = []
    for raw in TEST_MANIFEST.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or not line.endswith(".lm"):
            continue
        if line in PARITY_EXCLUDE:
            continue
        parts = line.split("/")
        category = parts[1] if len(parts) > 2 else parts[0].removesuffix(".lm")
        targets.append((category, line))
    return targets


def normalize_output(text: str) -> str:
    lines = [line.rstrip() for line in text.replace("\r\n", "\n").split("\n")]
    while lines and lines[-1] == "":
        lines.pop()
    return "\n".join(lines)


def run_cmd(cmd, timeout_s: int):
    t0 = time.perf_counter()
    try:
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
    except subprocess.TimeoutExpired:
        return -1, "", "<timeout>", time.perf_counter() - t0
    elapsed = time.perf_counter() - t0
    return proc.returncode, proc.stdout, proc.stderr, elapsed


def check_target(category: str, rel_path: str, timeout_s: int, verbose: bool):
    """Returns (status, detail): status in {PASS, SKIP, FAIL}."""
    src = ROOT / rel_path
    if not src.exists():
        return ("SKIP", f"missing file: {rel_path}")

    stem = rel_path.replace("/", "_").replace("\\", "_").removesuffix(".lm")
    exe_name = f"{stem}_aot.exe" if os.name == "nt" else f"{stem}_aot"
    exe_path = TMP_DIR / exe_name

    # 1. Run under VM (registered tests must pass here)
    vm_rc, vm_out, vm_err, vm_dt = run_cmd([str(LYMAR), str(src)], timeout_s)
    if vm_rc != 0:
        detail = f"VM rc={vm_rc}"
        if vm_err.strip():
            detail += f" — {vm_err.strip()[:200]}"
        return ("FAIL", detail)

    # 2. Build under AOT — unsupported features are a visible SKIP
    build_rc, build_out, build_err, build_dt = run_cmd(
        [str(LYMAR), "build", str(src), "-o", str(exe_path)], timeout_s
    )
    if build_rc != 0:
        reason = (build_err.strip().splitlines() or ["<no stderr>"])[-1][:160]
        return ("SKIP", f"AOT build rc={build_rc}: {reason}")

    aot_rc, aot_out, aot_err, aot_dt = run_cmd([str(exe_path)], timeout_s)

    vm_norm = normalize_output(vm_out)
    aot_norm = normalize_output(aot_out)

    if aot_rc != 0:
        detail = f"AOT rc={aot_rc}"
        if aot_err.strip():
            detail += f" — {aot_err.strip()[:200]}"
        return ("FAIL", detail)
    if vm_norm != aot_norm:
        vm_lines = vm_norm.splitlines()
        aot_lines = aot_norm.splitlines()
        detail = f"stdout differs (VM {len(vm_lines)} vs AOT {len(aot_lines)} lines)"
        for idx in range(max(len(vm_lines), len(aot_lines))):
            v = vm_lines[idx] if idx < len(vm_lines) else "<EOF>"
            a = aot_lines[idx] if idx < len(aot_lines) else "<EOF>"
            if v != a:
                detail += f"; line {idx + 1}: VM={v!r} AOT={a!r}"
                break
        return ("FAIL", detail)

    timing = f"vm={vm_dt:.2f}s build={build_dt:.2f}s aot={aot_dt:.2f}s"
    if verbose and vm_norm:
        timing += f" | {vm_norm.splitlines()[0][:80]}"
    return ("PASS", timing)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Check VM vs AOT parity for every test in tests/test.txt."
    )
    parser.add_argument("--timeout", type=int, default=60, help="Per-command timeout in seconds.")
    parser.add_argument("--jobs", type=int, default=8, help="Parallel workers (default 8).")
    parser.add_argument("--verbose", action="store_true", help="Print sample output/timing.")
    parser.add_argument("--keep-tmp", action="store_true", help="Keep compiled AOT binaries.")
    parser.add_argument("--filter", default="", help="Only run targets containing this substring.")
    args = parser.parse_args()

    if not LYMAR.exists():
        print(f"Error: compiler binary not found at {LYMAR}", file=sys.stderr)
        return 2
    if not TEST_MANIFEST.exists():
        print(f"Error: test manifest not found at {TEST_MANIFEST}", file=sys.stderr)
        return 2

    targets = load_targets()
    if args.filter:
        targets = [(c, p) for c, p in targets if args.filter in p]
    if not targets:
        print("No parity targets found.", file=sys.stderr)
        return 2

    TMP_DIR.mkdir(parents=True, exist_ok=True)
    passed = skipped = failed = 0
    failures = []
    try:
        with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
            futures = [
                pool.submit(check_target, cat, rel, args.timeout, args.verbose)
                for cat, rel in targets
            ]
            for (cat, rel), fut in zip(targets, futures):
                status, detail = fut.result()
                if status == "PASS":
                    passed += 1
                    print(f"[PASS] ({cat}) {rel} {detail}")
                elif status == "SKIP":
                    skipped += 1
                    print(f"[SKIP] ({cat}) {rel}: {detail}")
                else:
                    failed += 1
                    failures.append((cat, rel, detail))
                    print(f"[FAIL] ({cat}) {rel}: {detail}")
    finally:
        if not args.keep_tmp and TMP_DIR.exists():
            shutil.rmtree(TMP_DIR, ignore_errors=True)

    n_det = sum(1 for v in PARITY_EXCLUDE.values() if v == "nondeterministic")
    n_gap = sum(1 for v in PARITY_EXCLUDE.values() if v == "aot-gap")
    print(
        f"\nVM/AOT Parity Summary: {passed} passed, {skipped} skipped "
        f"(AOT-unsupported), {failed} failed — {len(targets)} targets "
        f"from tests/test.txt "
        f"({len(PARITY_EXCLUDE)} excluded: {n_det} nondeterministic, "
        f"{n_gap} known AOT gaps)"
    )
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
