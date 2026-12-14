from __future__ import annotations

import os
import socket
import subprocess
import tempfile
import unittest
from pathlib import Path

from builder.title import ROOT


def _compile(binary: Path) -> None:
    sources = [
        "ps5host/src/log.c",
        "ps5host/src/crash.c",
        "ps5host/src/debug.c",
        "ps5host/src/ini.c",
        "ps5host/src/paths.c",
        "ps5host/src/guest.c",
        "ps5host/src/boot.c",
        "ps5host/src/rt_stub.c",
        "tests/host_main.c",
    ]
    cmd = [
        "clang",
        "-std=c11",
        "-DHOST_BUILD",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fno-omit-frame-pointer",
        "-I",
        str(ROOT / "ps5host" / "include"),
        *[str(ROOT / rel) for rel in sources],
        "-pthread",
        "-o",
        str(binary),
    ]
    subprocess.run(cmd, check=True)


def _ready(proc: subprocess.Popen[str]) -> tuple[int, str]:
    assert proc.stdout
    line = proc.stdout.readline()
    if not line.startswith("READY "):
        raise AssertionError(line)
    port = int(line.split("port=")[1].split()[0])
    root = line.split("root=")[1].strip()
    return port, root


class DebugTests(unittest.TestCase):
    def test_canary_and_crash_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            binary = tmp_path / "host"
            _compile(binary)
            data = tmp_path / "data"
            data.mkdir()
            nm = subprocess.run(["nm", "-n", str(binary)], capture_output=True, text=True, check=True)
            symbols = []
            for line in nm.stdout.splitlines():
                parts = line.split()
                if len(parts) >= 3 and parts[1] in {"T", "t"}:
                    symbols.append(f"{parts[0]} {parts[2]}")
            (data / "symbols.txt").write_text("\n".join(symbols) + "\n", encoding="utf-8")
            (data / "sar.ini").write_text(
                "debug=1\ndebug_port=0\nallow_crash_test=1\nlog_heartbeat=0\n",
                encoding="utf-8",
            )
            env = os.environ.copy()
            env["SAR_PS5_DATA"] = str(data)
            proc = subprocess.Popen(
                [str(binary)],
                stdout=subprocess.PIPE,
                text=True,
                env=env,
            )
            try:
                port, _root = _ready(proc)
                script = ROOT / "tools" / "sar-debug.py"
                canary = subprocess.run(
                    ["python3", str(script), "--host", "127.0.0.1", "--port", str(port), "canary"],
                    capture_output=True,
                    text=True,
                    check=True,
                )
                self.assertTrue(canary.stdout.startswith("SARPS5OK"))
                state = subprocess.run(
                    ["python3", str(script), "--host", "127.0.0.1", "--port", str(port), "state"],
                    capture_output=True,
                    text=True,
                    check=True,
                )
                self.assertIn("pc=0x0", state.stdout)
                self.assertIn("name=debug", state.stdout)
                sock = socket.create_connection(("127.0.0.1", port), timeout=2)
                sock.settimeout(2)
                buf = b""
                while not buf.endswith(b"\n"):
                    buf += sock.recv(1)
                sock.sendall(b"CRASHTEST CONFIRM\n")
                sock.recv(128)
                sock.close()
                proc.wait(timeout=5)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=5)
                if proc.stdout:
                    proc.stdout.close()
            crashes = list((data / "logs").glob("crash-*.log"))
            self.assertEqual(len(crashes), 1)
            text = crashes[0].read_text(encoding="utf-8")
            self.assertIn("signal=11", text)
            self.assertIn("guest_pc=0x0", text)
            self.assertIn("CRASHTEST requested", text)
            self.assertIn("rip=0x", text)
            self.assertTrue("host_boot" in text or "debug_main" in text or "handle_line" in text)
