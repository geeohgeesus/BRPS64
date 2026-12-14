"""Verify the PS5 four-lane arithmetic against the recompiler's scalar reference."""
import ast
import os
import platform
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class ConsoleVectorMath(unittest.TestCase):
    def test_guest_f32_results(self):
        if platform.machine().lower() not in {"x86_64", "amd64"}:
            self.skipTest("The PS5 arithmetic test runs on x86-64")
        compiler = os.environ.get("CXX") or shutil.which("clang++") or shutil.which("clang++-18")
        runtime = ROOT / ".deps/SpaceAnimalsRecomp/recomp/runtime"
        if not compiler or not (runtime / "cpu.h").is_file():
            self.skipTest("The host compiler and recompiler headers are required")
        sink = ast.parse((ROOT / "compiler/sink.py").read_text())
        helper = next(ast.literal_eval(n.value) for n in sink.body if isinstance(n, ast.Assign)
                      and any(isinstance(t, ast.Name) and t.id == "VECTOR_ARITHMETIC" for t in n.targets))
        with tempfile.TemporaryDirectory() as folder:
            directory = Path(folder)
            (directory / "ps5_vector_arithmetic.h").write_text(helper)
            binary = directory / "console-vector-math"
            subprocess.run([compiler, "-std=c++17", "-O1", "-ffp-contract=off",
                            "-I", str(runtime), "-I", str(directory), "-include", "clang_compat.h",
                            str(ROOT / "tests/test_console_vector_math.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=20)
