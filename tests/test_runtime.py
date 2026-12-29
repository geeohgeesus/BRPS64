from __future__ import annotations

import subprocess
import tempfile
import unittest
from pathlib import Path

from builder.title import ROOT


class RuntimeTests(unittest.TestCase):
    def test_relocated_guest_fs_and_dispatch(self) -> None:
        build_dir = tempfile.TemporaryDirectory(prefix="sar-runtime-test-")
        self.addCleanup(build_dir.cleanup)
        binary = Path(build_dir.name) / "runtime-test"
        sources = [
            "ps5host/src/log.c",
            "ps5host/src/crash.c",
            "ps5host/src/debug.c",
            "ps5host/src/ini.c",
            "ps5host/src/paths.c",
            "ps5host/src/guest.c",
            "ps5host/src/boot.c",
            "runtime/src/memory.c",
            "runtime/src/dispatch.c",
            "runtime/src/shader.c",
            "runtime/src/hid.c",
            "runtime/src/hid_coop.c",
            "runtime/src/fs.c",
            "runtime/src/svc.c",
            "runtime/src/ipc_hle.c",
            "runtime/src/game_language.c",
            "runtime/src/ipc_svc.c",
            "runtime/src/boot.c",
            "runtime/src/blob_load.c",
            "runtime/src/sample_guest.c",
            "tests/test_runtime_main.c",
            "tests/test_thread_waits.c",
            "tests/test_game_services.c",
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
            "-I",
            str(ROOT / "runtime" / "include"),
            "-I",
            str(ROOT / "runtime" / "src"),
            *[str(ROOT / rel) for rel in sources],
            "-pthread",
            "-Wl,--wrap=pthread_cond_timedwait",
            "-lm",
            "-o",
            str(binary),
        ]
        subprocess.run(cmd, check=True)
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertIn("SELFTEST ok", result.stdout)
