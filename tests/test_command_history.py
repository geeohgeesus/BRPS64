from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest


class CommandHistoryTest(unittest.TestCase):
    def test_submission_and_storage_reuse(self):
        root = Path(__file__).resolve().parents[1]
        compiler = os.environ.get("CXX") or shutil.which("clang++-18") or shutil.which("c++")
        self.assertTrue(compiler)
        with tempfile.TemporaryDirectory() as temp:
            exe = Path(temp) / "history"
            subprocess.run([compiler, "-std=c++17", "-O2", "-pthread", "-I", str(root / "runtime/graphics"),
                            str(root / "tests/test_command_history.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
