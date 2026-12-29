import subprocess
import tempfile
import unittest
from pathlib import Path

from builder.title import ROOT


class CoopTests(unittest.TestCase):
    def test_controller_pairing_roles_and_reconnect(self):
        with tempfile.TemporaryDirectory() as td:
            binary = Path(td) / "coop-test"
            subprocess.run([
                "clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DBR_HID_TEST",
                "-Iruntime/include", "-Iruntime/src", "-Ips5host/include",
                "runtime/src/hid.c", "runtime/src/hid_coop.c", "tests/test_coop_main.c",
                "-pthread", "-o", str(binary),
            ], cwd=ROOT, check=True)
            subprocess.run([str(binary)], check=True, timeout=10)
