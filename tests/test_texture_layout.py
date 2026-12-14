from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest


class TextureMemoryTest(unittest.TestCase):
    def test_storage_footprints(self):
        root = Path(__file__).resolve().parents[1]
        compiler = os.environ.get("CXX") or shutil.which("clang++-18") or shutil.which("c++")
        self.assertTrue(compiler)
        with tempfile.TemporaryDirectory() as temp:
            exe = Path(temp) / "layout"
            subprocess.run([compiler, "-std=c++17", "-O2", "-I", str(root / "runtime/graphics"),
                            str(root / "tests/test_texture_layout.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
