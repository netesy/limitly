#!/usr/bin/env python3
"""Focused regression tests for `lymar brute`."""

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def run_brute(lymar_path, args, timeout=120):
    cmd = [lymar_path, "brute"] + args
    return subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
    )


def main():
    parser = argparse.ArgumentParser(description="Run brute regression tests")
    parser.add_argument("-p", "--path", default="bin/lymar.exe" if os.name == "nt" else "bin/lymar")
    args = parser.parse_args()

    lymar_path = os.path.abspath(args.path)
    if not os.path.exists(lymar_path):
        print(f"Error: Lymar executable not found at {lymar_path}")
        sys.exit(1)

    failures = []
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)

        # 1. Lint fix is applied.
        lint_file = td / "lint.lm"
        lint_file.write_text("fn main() {\n    var x = 5;\n    print(x);\n}\n")
        r = run_brute(lymar_path, ["--style", str(lint_file)])
        if r.returncode != 0:
            failures.append(("lint_fix", f"exit {r.returncode}\n{r.stdout}\n{r.stderr}"))
        elif "val x = 5;" not in lint_file.read_text():
            failures.append(("lint_fix", f"file not fixed:\n{lint_file.read_text()}"))

        # 2. Dry-run does not write files.
        dry_file = td / "dry.lm"
        dry_file.write_text("fn main() {\n    var x = 5;\n    print(x);\n}\n")
        original = dry_file.read_text()
        r = run_brute(lymar_path, ["--style", "--dry-run", str(dry_file)])
        if dry_file.read_text() != original:
            failures.append(("dry_run", f"file was modified:\n{dry_file.read_text()}"))
        if "dry-run" not in (r.stdout + r.stderr).lower() and "would fix" not in (r.stdout + r.stderr).lower():
            failures.append(("dry_run", f"no dry-run message:\n{r.stdout}\n{r.stderr}"))

        # 3. Build failure yields non-zero exit.
        build_file = td / "buildfail.lm"
        build_file.write_text("fn main() {\n    unknown_func();\n}\n")
        r = run_brute(lymar_path, ["--entry", str(build_file), str(build_file)])
        if r.returncode == 0:
            failures.append(("build_failure", f"expected non-zero exit:\n{r.stdout}\n{r.stderr}"))
        combined = r.stdout + r.stderr
        if "cannot find function" not in combined and "Build" not in combined:
            failures.append(("build_failure", f"no build error reported:\n{combined}"))

        # 4. Run failure yields non-zero exit.
        run_file = td / "runfail.lm"
        run_file.write_text('fn main() {\n    assert(false, "boom");\n}\n')
        r = run_brute(lymar_path, ["--entry", str(run_file), str(run_file)])
        if r.returncode == 0:
            failures.append(("run_failure", f"expected non-zero exit:\n{r.stdout}\n{r.stderr}"))
        combined = r.stdout + r.stderr
        if "Assertion failed" not in combined and "Run failed" not in combined:
            failures.append(("run_failure", f"no run failure reported:\n{combined}"))

        # 5. Unknown identifier in value context is not auto-renamed.
        unknown_file = td / "unknown.lm"
        unknown_file.write_text("fn main() {\n    var x = prnt;\n}\n")
        r = run_brute(lymar_path, ["--entry", str(unknown_file), str(unknown_file)])
        if "print" in unknown_file.read_text():
            failures.append(("unknown_rename", f"unstable rename applied:\n{unknown_file.read_text()}"))

        # 6. Nested call argument edit replaces only the argument.
        nested_file = td / "nested.lm"
        nested_file.write_text('fn f(a: int) { print(a); }\nfn main() {\n    f(foo("hello"));\n}\nfn foo(x: str): str { return x; }\n')
        r = run_brute(lymar_path, ["--entry", str(nested_file), str(nested_file)])
        if r.returncode == 0:
            failures.append(("nested_call_edit", f"unsafe cast was auto-applied:\n{nested_file.read_text()}"))
        if 'f(foo("hello") as int);' in nested_file.read_text():
            failures.append(("nested_call_edit", f"unsafe cast was auto-applied:\n{nested_file.read_text()}"))

        # 7. Multiple argument edits target the correct arguments.
        multi_file = td / "multi.lm"
        multi_file.write_text('fn f(a: int, b: str) { print(a); print(b); }\nfn main() {\n    f("hello", 42);\n}\n')
        r = run_brute(lymar_path, ["--entry", str(multi_file), str(multi_file)])
        if r.returncode == 0:
            failures.append(("multi_arg_edit", f"unsafe cast was auto-applied:\n{multi_file.read_text()}"))
        text = multi_file.read_text()
        if 'f("hello" as int, 42 as str);' in text:
            failures.append(("multi_arg_edit", f"unsafe cast was auto-applied:\n{text}"))

        # 8. Assignment edit leaves the trailing semicolon in place.
        assign_file = td / "assign.lm"
        assign_file.write_text('fn main() {\n    var x: int = 0;\n    x = "hello";\n    print(x);\n}\n')
        r = run_brute(lymar_path, ["--entry", str(assign_file), str(assign_file)])
        if r.returncode == 0:
            failures.append(("assign_edit", f"unsafe cast was auto-applied:\n{assign_file.read_text()}"))
        if 'x = "hello" as int;' in assign_file.read_text():
            failures.append(("assign_edit", f"unsafe cast was auto-applied:\n{assign_file.read_text()}"))

    if failures:
        print(f"FAILED: {len(failures)} brute test(s)")
        for name, detail in failures:
            print(f"\n[{name}]\n{detail}")
        sys.exit(1)
    print("All brute regression tests passed.")
    sys.exit(0)


if __name__ == "__main__":
    main()