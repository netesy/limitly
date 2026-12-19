import os
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
COMPILER = Path(os.environ.get("LYMAR_EXECUTABLE", ROOT / "bin" / "lymar.exe")).resolve()
SOURCE = ROOT / "tests" / "purity_effects_test.lm"

class PurityEffectsTests(unittest.TestCase):
    def run_with_debug(self):
        env = dict(os.environ, LYMAR_DEBUG_PURITY="1")
        result = subprocess.run(
            [str(COMPILER), "run", str(SOURCE), "--no-cache"],
            cwd=ROOT, capture_output=True, text=True, timeout=120, env=env,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stderr

    def test_pure_function(self):
        stderr = self.run_with_debug()
        self.assertIn("PURITY: pure_add = pure", stderr)

    def test_io_effect(self):
        stderr = self.run_with_debug()
        self.assertIn("PURITY: io_func = impure effects=[io] capabilities=[filesystem]", stderr)

    def test_mutate_effect(self):
        stderr = self.run_with_debug()
        self.assertIn("PURITY: mutate_func = impure effects=[mutates]", stderr)

    def test_concurrency_effect(self):
        stderr = self.run_with_debug()
        self.assertIn("PURITY: concurrency_func = impure effects=[concurrency] capabilities=[concurrency]", stderr)

    def test_io_capability(self):
        stderr = self.run_with_debug()
        self.assertIn("capabilities=[filesystem]", stderr)

    def test_concurrency_capability(self):
        stderr = self.run_with_debug()
        self.assertIn("capabilities=[concurrency]", stderr)

if __name__ == "__main__":
    unittest.main()
