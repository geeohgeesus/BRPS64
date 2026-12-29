from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest


class DebugMenuTests(unittest.TestCase):
    def test_native_pause_and_controller_navigation(self):
        root = Path(__file__).resolve().parents[1]
        cc = os.environ.get("CC") or shutil.which("clang-18") or "cc"
        cxx = os.environ.get("CXX") or shutil.which("clang++-18") or "c++"
        with tempfile.TemporaryDirectory() as temp:
            exe = Path(temp) / "pause-test"
            subprocess.run([cxx, "-std=c++17", "-I", str(root / ".deps/SpaceAnimalsRecomp/recomp/runtime"),
                            str(root / "tests/test_mission_debug.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)
            subprocess.run([cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-pthread",
                            "-I", str(root / "ps5host/include"), "-I", str(root / "runtime/include"),
                            str(root / "runtime/src/game_language.c"),
                            str(root / "tests/test_debug_controls.c"), str(root / "games/spaceanimals/debug_menu.c"),
                            "-o", str(exe)], check=True)
            subprocess.run([str(exe), temp], check=True)
