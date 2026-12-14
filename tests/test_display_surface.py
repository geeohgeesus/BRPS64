import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class DisplaySurfaceTests(unittest.TestCase):
    def test_display_surface(self):
        cc = shutil.which("cc") or shutil.which("clang")
        if not cc:
            self.skipTest("a host C compiler is required")
        includes = shlex.split(os.environ.get("CPPFLAGS", ""))
        headers = subprocess.run([cc, *includes, "-E", "-x", "c", "-"],
                                 input="#include <vulkan/vulkan.h>\n", text=True,
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if headers.returncode:
            self.skipTest("Vulkan development headers are required")
        with tempfile.TemporaryDirectory() as build:
            exe = Path(build) / "display-surface-test"
            subprocess.run([cc, *includes, "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-I", str(ROOT / "runtime/include"), str(ROOT / "runtime/src/display_surface.c"),
                            str(ROOT / "tests/test_display_surface.c"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True, timeout=5)
