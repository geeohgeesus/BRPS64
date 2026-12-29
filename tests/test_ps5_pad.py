"""Exercise the PS5 controller driver against mock pad and user services."""
import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

from builder.title import ROOT


class Ps5PadTest(unittest.TestCase):
    def test_second_player_and_gravity(self):
        with tempfile.TemporaryDirectory() as temp:
            exe = Path(temp) / "test_ps5_pad"
            subprocess.run([
                *shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-D_POSIX_C_SOURCE=200809L",
                "-O1", "-Wall", "-Wextra", "-Werror", "-Ips5host/include",
                "tests/test_ps5_pad_mock.c", "-Wl,--wrap=clock_gettime", "-o", str(exe),
            ], check=True, cwd=ROOT)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("PASS", run.stdout)
