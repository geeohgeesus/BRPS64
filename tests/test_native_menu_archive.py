import struct
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from builder import native_debug_rows as menu, online_labels


class NativeMenuArchiveTest(unittest.TestCase):
    def test_appended_assets_and_aliases(self):
        names = [menu.ARWING, menu.MISSION, menu.CONTROLS, menu.GAMEPLAY, "0000000000000001",
                 *online_labels.ASSETS]
        strings = b"".join(name.encode() + b"\0" for name in names)
        header = struct.pack("<4sII", b"VZIP", len(names), len(strings))
        data_start = (len(header) + menu.TABLE.size * len(names) + len(strings) + 15) & ~15
        offsets = [data_start + n * 16 for n in (0, 1, 2, 3, 1, 4, 5)]
        table = b"".join(menu.TABLE.pack(i * 17, 0, offset, 2, 2, 0, 0)
                         for i, offset in enumerate(offsets))
        original = (header + table + strings).ljust(data_start, b"\0") + b"{}".ljust(16, b"\0") * 6

        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp) / "data.zip"
            sidecar = Path(tmp) / "menu.bin"
            game.write_bytes(original)
            for payloads, expected_mode in [
                ([bytes(range(47)), bytes(range(79)), bytes(range(91))], 0),
                ([b"first " * 80, b"second " * 110, b"third " * 110], 1),
            ]:
                with self.subTest(mode=expected_mode):
                    labels = {online_labels.MENUS: payloads[1]}
                    with patch.object(menu, "patch_level", side_effect=payloads), patch.object(
                            online_labels, "build_edits", return_value=labels):
                        menu.write_overlay(game, sidecar)
                    encoded = sidecar.read_bytes()
                    magic, size, count, revision = menu.HEADER.unpack_from(encoded)
                    self.assertEqual((magic, size, revision), (menu.MAGIC, len(original), 3))
                    merged = bytearray(original)
                    for i in range(count):
                        start, length, payload, _, replaces = menu.RECORD.unpack_from(
                            encoded, menu.HEADER.size + i * menu.RECORD.size)
                        if not replaces:
                            self.assertEqual(start, len(merged))
                        merged[start:start + length] = encoded[payload:payload + length]
                    for i in [0, 1, 3, 4, 5]:
                        _, _, start, packed, size, mode, _ = menu.TABLE.unpack_from(
                            merged, len(header) + i * menu.TABLE.size)
                        self.assertEqual(start % 16, 0)
                        self.assertEqual(mode, expected_mode)
                        self.assertEqual(packed == size, mode == 0)
                        self.assertLessEqual(packed, size)
                        self.assertEqual(menu.unpack(bytes(merged[start:start + packed]), size, mode),
                                         payloads[{0: 0, 1: 1, 3: 2, 4: 1, 5: 1}[i]])
                    self.assertEqual(menu.TABLE.unpack_from(merged, len(header) + menu.TABLE.size)[2:6],
                                     menu.TABLE.unpack_from(merged, len(header) + 4 * menu.TABLE.size)[2:6])
