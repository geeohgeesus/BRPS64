from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from builder.identify import DumpError, identify_dump
from builder.nup import Nup, build_nup
from builder.pipeline import find_nso, plan_steps
from builder.title import load_title


TID = 0x0400E88025B1A000


def sample_bytes(compressed: bool = False) -> bytes:
    return build_nup(
        [
            {
                "title_id": TID,
                "version": 0,
                "kind": 0,
                "files": [("exefs/main", b"base-main", False)],
            },
            {
                "title_id": TID,
                "version": 131072,
                "kind": 1,
                "files": [
                    ("exefs/main", b"not-an-nso", False),
                    ("romfs/note.txt", b"synthetic-romfs", compressed),
                ],
            },
        ]
    )


class NupTests(unittest.TestCase):
    def test_roundtrip(self) -> None:
        blob = sample_bytes(compressed=True)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "game.nup"
            path.write_bytes(blob)
            with Nup(path) as nup:
                self.assertEqual(len(nup.contents), 2)
                patch = nup.contents[1]
                self.assertEqual(patch.version, 131072)
                self.assertEqual(patch.title_id, TID)
                names = [rel for rel, _info in patch.files]
                self.assertEqual(names, ["exefs/main", "romfs/note.txt"])
                written = nup.extract(Path(tmp) / "out", 1)
            self.assertEqual((Path(tmp) / "out" / "exefs" / "main").read_bytes(), b"not-an-nso")
            self.assertEqual((Path(tmp) / "out" / "romfs" / "note.txt").read_bytes(), b"synthetic-romfs")
            self.assertEqual(len(written), 2)
            self.assertEqual(find_nso(Path(tmp) / "out" / "exefs"), [])
            with Nup(path) as nup:
                again = nup.extract(Path(tmp) / "out", 1)
            self.assertEqual(len(again), 2)
            self.assertEqual((Path(tmp) / "out" / "romfs" / "note.txt").read_bytes(), b"synthetic-romfs")

    def test_identify_and_reject_xci(self) -> None:
        title = load_title()
        with tempfile.TemporaryDirectory() as tmp:
            nup = Path(tmp) / "game.nup"
            nup.write_bytes(sample_bytes())
            report = identify_dump(nup, title)
            self.assertEqual(report.versions, [0, 131072])
            self.assertEqual((title["game_version"], title["game_version_name"]), (131072, "1.2.0"))
            self.assertIn("update 1.2.0", plan_steps(False, False)[0])
            wrong = Path(tmp) / "other.nup"
            wrong.write_bytes(
                build_nup(
                    [
                        {
                            "title_id": 0x100,
                            "version": 131072,
                            "kind": 1,
                            "files": [("exefs/main", b"x", False)],
                        }
                    ]
                )
            )
            with self.assertRaises(DumpError):
                identify_dump(wrong, title)
            xci = Path(tmp) / "card.xci"
            blob = bytearray(0x120)
            blob[0x100:0x104] = b"HEAD"
            xci.write_bytes(blob)
            with self.assertRaises(DumpError) as caught:
                identify_dump(xci, title)
            self.assertIn("does not decrypt", str(caught.exception))

    def test_identify_does_not_slurp_the_file(self) -> None:
        title = load_title()
        real = Path.read_bytes

        def boom(self, *args, **kwargs):
            raise MemoryError("read_bytes")

        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "game.nup"
            path.write_bytes(sample_bytes())
            Path.read_bytes = boom
            try:
                report = identify_dump(path, title)
            finally:
                Path.read_bytes = real
        self.assertEqual(report.title_id, TID)

    def test_plan_mentions_lift_and_not_decryption(self) -> None:
        steps = " ".join(plan_steps(True, True))
        self.assertIn("recompiler", steps)
        self.assertIn("images", steps)
        self.assertIn("shaders", steps)
        self.assertIn("nothing is decrypted", steps)
        self.assertNotIn("lier", steps)
        self.assertNotIn("KILL", steps)
