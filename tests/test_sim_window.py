from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest


class SimulationWindowTest(unittest.TestCase):
    def test_slow_pass_and_missing_samples(self):
        src = Path(__file__).with_suffix(".cpp")
        cxx = os.getenv("CXX") or shutil.which("clang++-18") or shutil.which("c++")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "sim_window"
            subprocess.run([cxx, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                            str(src), "-o", str(exe)], check=True)
            subprocess.run([exe], check=True)
