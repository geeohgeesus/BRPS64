import importlib.util
import json
import struct
import sys
import types
import unittest
import zlib
from pathlib import Path
from unittest.mock import patch

from builder import online_labels


class ConsoleMenuArchiveTest(unittest.TestCase):
    def test_emitted_game_archive(self):
        output = []
        bridge = types.SimpleNamespace(crc32=zlib.crc32, save_overlay=output.append)
        recipe = Path(__file__).resolve().parents[1] / "compiler" / "brps64_overlay.py"
        spec = importlib.util.spec_from_file_location("console_menu_fixture", recipe)
        menu = importlib.util.module_from_spec(spec)
        with patch.dict(sys.modules, {"_brtools": bridge, "brps64_online_labels": online_labels}):
            spec.loader.exec_module(menu)

        names = [menu.ARWING, menu.MISSION, menu.CONTROLS, menu.GAMEPLAY, "0000000000000001", "0000000000000002",
                 *online_labels.ASSETS]
        strings = b"".join(k.encode() + b"\0" for k in names)
        head = struct.pack("<4sII", b"VZIP", len(names), len(strings))
        base = (len(head) + len(names) * menu.TABLE.size + len(strings) + 15) & ~15
        table = b"".join(menu.TABLE.pack(i*17, 0, base + j*16, 2, 2, 0, 0)
                         for i, j in enumerate((0, 1, 2, 3, 1, 3, 4, 5)))
        archive = (head + table + strings).ljust(base, b"\0") + b"{}".ljust(16, b"\0") * 6
        source = types.SimpleNamespace(size=len(archive), read=lambda pos, size: archive[pos:pos + size],
                                       package=lambda rec: archive[rec[0]:rec[0] + rec[1]])
        edits = [json.dumps({"option": label}).encode() for label in ("controls", "graphics", "language")]
        labels = {online_labels.MENUS: b"online label"}
        with patch.object(menu, "patch_level", side_effect=edits), patch.object(
                online_labels, "build_edits", return_value=labels):
            menu.make_overlay(source)

        overlay, = output
        magic, size, count, revision = menu.HEADER.unpack_from(overlay)
        self.assertEqual((magic, size, revision), (menu.MAGIC, len(archive), 3))
        image = bytearray(archive)
        for i in range(count):
            at, n, payload, crc, replaced = menu.RECORD.unpack_from(
                overlay, menu.HEADER.size + i * menu.RECORD.size)
            if replaced:
                self.assertEqual(zlib.crc32(image[at:at + n]), crc)
            else:
                self.assertEqual(at, len(image))
            image[at:at + n] = overlay[payload:payload + n]
        for index, expected in [(0, edits[0]), (1, edits[1]), (4, edits[1]), (3, edits[2]), (5, edits[2]),
                                (6, labels[online_labels.MENUS]), (7, b"{}")]:
            _, _, start, stored, decoded, codec, _ = menu.TABLE.unpack_from(
                image, len(head) + index * menu.TABLE.size)
            self.assertEqual((start % 16, codec, stored, decoded), (0, 0, len(expected), len(expected)))
            self.assertEqual(image[start:start + stored], expected)
