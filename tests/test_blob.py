from __future__ import annotations

import subprocess
import unittest
from pathlib import Path

from builder.title import ROOT


class BlobTests(unittest.TestCase):
    def test_side_elf_relocations(self) -> None:
        work = Path("/tmp/sar-blob-test")
        work.mkdir(exist_ok=True)
        fixture = work / "fixture.so"
        binary = work / "loader"
        subprocess.run(
            ["gcc", "-shared", "-fPIC", "-o", str(fixture), str(ROOT / "tests" / "blob_fixture.c")],
            check=True,
        )
        sources = [
            "ps5host/src/log.c",
            "ps5host/src/crash.c",
            "ps5host/src/debug.c",
            "ps5host/src/ini.c",
            "ps5host/src/paths.c",
            "ps5host/src/guest.c",
            "runtime/src/memory.c",
            "runtime/src/fs.c",
            "runtime/src/hid.c",
            "runtime/src/hid_coop.c",
            "runtime/src/dispatch.c",
            "runtime/src/svc.c",
            "runtime/src/ipc_hle.c",
            "runtime/src/game_language.c",
            "runtime/src/ipc_svc.c",
            "runtime/src/blob_load.c",
            "tests/test_blob_main.c",
        ]
        subprocess.run(
            [
                "clang",
                "-std=c11",
                "-DHOST_BUILD",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(ROOT / "ps5host" / "include"),
                "-I",
                str(ROOT / "runtime" / "include"),
                *[str(ROOT / rel) for rel in sources],
                "-pthread",
                "-lm",
                "-o",
                str(binary),
            ],
            check=True,
        )
        result = subprocess.run([str(binary), str(fixture)], capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertIn("RELOC ok", result.stdout)
        self.assertIn("BLOB ok", result.stdout)
