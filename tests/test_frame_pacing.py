from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest


class FramePacingTest(unittest.TestCase):
    def test_display_timeline_and_warmup(self):
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            binary = path / "test_pace"
            cxx = os.getenv("CXX") or shutil.which("clang++-18") or shutil.which("c++")
            subprocess.run([cxx, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                            str(root / "tests/test_frame_pacing.cpp"), "-o", str(binary)], check=True)
            log = path / "boot.log"
            def run():
                return subprocess.check_output([binary, folder + "/", log], text=True).splitlines()
            self.assertEqual(run(), [])
            big = "1"*16
            hot = "2"*16
            quick = "3"*16
            missing = "4"*16
            for key, size in [(big, 400000), (hot, 96), (quick, 48), (missing, 500000)]:
                (path / (key+".spv")).write_bytes(bytes(size))
                if key != missing:
                    (path / (key+".meta")).write_text("stage\n")
            self.assertEqual(run(), [big])
            log.write_text("".join(
                f"5.0 [vk] fragment shader {key} prepared at first use in {ms} ms (frame 12)\n"
                for key, ms in [(missing, 345), (hot, 420), (quick, 2), (hot, 80), ("../x", 200)]))
            self.assertEqual(run(), [hot, big])
