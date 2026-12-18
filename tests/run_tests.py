"""
Lymar Test Suite Runner
"""

import subprocess
import sys
import os
import glob
import time

lymar_path = os.path.abspath(os.environ.get("LYMAR_EXECUTABLE", "bin/lymar.exe" if os.name == "nt" else "bin/lymar"))

# On Windows, liblymar_ssl.dll depends on MSYS2 runtime DLLs (OpenSSL, zlib,
# libregex, libintl, ...). Add the MSYS2 mingw64 bin directory to PATH when it
# exists so FFI-backed stdlib tests load the shared library in any shell.
if os.name == "nt":
    msys_mingw_bin = r"C:\msys64\mingw64\bin"
    if os.path.isdir(msys_mingw_bin):
        current_path = os.environ.get("PATH", "")
        if not current_path.lower().startswith(msys_mingw_bin.lower() + os.pathsep):
            os.environ["PATH"] = msys_mingw_bin + os.pathsep + current_path

# LYMAR_NO_CACHE=1 compiles every test cold. A cached artifact can make a broken
# source file look green, so use this when std/ or the compiler changed.
no_cache = os.environ.get("LYMAR_NO_CACHE", "") == "1"

def load_tests_from_file(file_path):
    test_files = []
    if not os.path.exists(file_path):
        return test_files
    with open(file_path, "r") as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith("#"):
                test_files.append(line)
    return test_files

test_manifest_path = os.path.join(os.path.dirname(__file__), "test.txt")
tests = load_tests_from_file(test_manifest_path)

# UI and graphics tests load large std.ui/std.gui/std.d3 modules and run
# bounded render loops. They take longer than the 3s default, so give them
# the same 25s budget as the other slow tests instead of reporting a
# false HANG/TIMEOUT.
ui_tests = {
 "tests/d3_gpu_test.lm",
 "tests/d3_gui_mix.lm",
 "tests/d3_phase2_test.lm",
 "tests/d3_sculpt_test.lm",
 "tests/d3_test.lm",
 "tests/d3_texture_checker.lm",
 "tests/d3_texture_test.lm",
 "tests/draw_list_test.lm",
 "tests/game/test_imgui.lm",
 "tests/game/test_imgui_expanded.lm",
 "tests/game/test_scene_state_machine.lm",
 "tests/game/test_showcase_headless.lm",
 "tests/game_showcase.lm",
 "tests/gfx_native/d3d11_pipeline.lm",
 "tests/gg_native/gg_smoke.lm",
 "tests/gpu_native/vk_tri.lm",
 "tests/gpu_text_window.lm",
 "tests/graphics_triangle_test.lm",
 "tests/native_linux.lm",
 "tests/native_numpad.lm",
 "tests/native_win32.lm",
 "tests/scroll_clipping_pixel_test.lm",
 "tests/std_gg_smoke.lm",
 "tests/text_bidi_shaping.lm",
 "tests/text_render_test.lm",
 "tests/ui_component_skeleton.lm",
 "tests/ui_containers.lm",
 "tests/ui_form_widgets.lm",
 "tests/ui_gallery.lm",
 "tests/ui_m5_perf.lm",
 "tests/ui_more_widgets.lm",
 "tests/ui_reactive.lm",
 "tests/ui_unicode_scalar_test.lm",
 "tests/ui_widgets.lm",
 "tests/widget_skin_parity_test.lm",
}

# Tests that create a real OS window. On a headless Linux session they cannot
# run, so report an explicit SKIP with the reason instead of waiting for the
# timeout and reporting a false hang.
requires_display = {
 "tests/d3_gui_mix.lm",
 "tests/d3_texture_checker.lm",
 "tests/d3_texture_test.lm",
 "tests/draw_list_test.lm",
 "tests/game/test_showcase_headless.lm",
 "tests/game_showcase.lm",
 "tests/gfx_native/d3d11_pipeline.lm",
 "tests/gg_native/gg_smoke.lm",
 "tests/gpu_native/vk_tri.lm",
 "tests/gpu_text_window.lm",
 "tests/native_linux.lm",
 "tests/native_numpad.lm",
 "tests/native_win32.lm",
}


def has_display():
    if os.name == "nt" or sys.platform == "darwin":
        return True
    return bool(os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY"))


# Tests that need extra time (resource creation, crypto, network)
slow_tests = {
 "tests/lir/devirtualization_lir_test.lm",
 "tests/stdlib/crypto/hash_test.lm",
 "tests/stdlib/net/net_test.lm",
 "tests/stdlib/io/io_extended_test.lm",
 "tests/stdlib/semver_test.lm",
 "tests/stdlib/math_module_test.lm",
 "tests/stdlib/io_module_test.lm",
 "tests/stdlib/fs_module_test.lm",
 "tests/stdlib/path_module_test.lm",
 "tests/stdlib/env_module_test.lm",
 "tests/stdlib/process_module_test.lm",
 "tests/stdlib/time_module_test.lm",
 "tests/stdlib/random_module_test.lm",
 "tests/stdlib/parse_module_test.lm",
 "tests/stdlib/format_module_test.lm",
 "tests/ffi/test_font_lib.lm",
 "tests/ffi/bench_ffi.lm",
 "tests/stdlib/collections/queue_stack_bitset_test.lm",
} | ui_tests

if __name__ == "__main__":
    passed = 0
    failed = 0
    hung = 0
    skipped = 0

    print("====================================================")
    print("Running Lymar Tests Individually (3s/25s Timeout)")
    print("====================================================")

    for test in tests:
        test_path = os.path.normpath(test)
        if not os.path.exists(test_path):
            print(f"Skipping {test_path} (does not exist)")
            continue
        if test in requires_display and not has_display():
            print(f"SKIP: {test} (requires a windowing display)")
            skipped += 1
            continue

        timeout = (25.0 if test in slow_tests else 3.0) * float(os.environ.get(
            "LYMAR_TEST_TIMEOUT_SCALE", "8" if no_cache else "1"))
        cmd = [lymar_path, "run", test_path]
        if no_cache:
            cmd.append("--no-cache")
        start_time = time.time()
        try:
            res = subprocess.run(
                cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=timeout
            )
            duration = time.time() - start_time

            # Check output for typical error patterns. Diagnostic/runtime error
            # markers are checked on stderr: tests may intentionally print text
            # such as "Error: Something went wrong" to stdout.
            has_error_pattern = False
            for pattern in ["error[E", "Error:", "RuntimeError", "SemanticError", "BytecodeError", "[ ] FAIL", "ASSERT FAIL", "Assertion failed"]:
                if pattern in res.stderr:
                    has_error_pattern = True
                    break
            for pattern in ["[ ] FAIL", "ASSERT FAIL"]:
                if pattern in res.stdout:
                    has_error_pattern = True
                    break

            if res.returncode == 0 and not has_error_pattern:
                print(f"PASS: {test} ({duration:.2f}s)")
                passed += 1
            else:
                print(f"FAIL: {test} (exit code: {res.returncode})")
                print("--- STDOUT ---")
                print(res.stdout)
                print("--- STDERR ---")
                print(res.stderr)
                print("--------------")
                failed += 1

        except subprocess.TimeoutExpired:
            print(f"HANG / TIMEOUT: {test} (killed after {timeout}s)")
            hung += 1
            failed += 1

    print("====================================================")
    print(f"Summary: PASSED={passed}, FAILED={failed} (including HUNG={hung}), SKIPPED={skipped}")
    print("====================================================")

    if failed > 0:
        sys.exit(1)
    else:
        sys.exit(0)
