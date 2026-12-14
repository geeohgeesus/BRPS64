import json
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

from builder.onion_health import MARKER, health_flag_offset, publish_health_profile
from builder.title import ROOT, load_title


def title_elf(extra_marker=False, relro=False):
    data = bytearray(1024)
    data[:6] = b"\x7fELF\x02\x01"
    struct.pack_into("<Q", data, 32, 64)
    struct.pack_into("<HH", data, 54, 56, 3)
    def header(index, kind, flags, file_offset, address, size):
        struct.pack_into("<IIQQQQQQ", data, 64 + index * 56, kind, flags, file_offset,
                         address, address, size, size, 16)
    header(0, 1, 5, 0, 0x4000, 384)
    header(1, 1, 6, 400, 0x6000, 128)
    header(2, 0x6474e552, 4, 400, 0x6000, 64 if relro else 8)
    data[416:416 + len(MARKER)] = MARKER
    if extra_marker:
        data[448:448 + len(MARKER)] = MARKER
    return data


class OnionHealthTests(unittest.TestCase):
    def test_offset_and_profile(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            elf = root / "title.elf"
            elf.write_bytes(title_elf())
            title = load_title()
            param = {"titleId": title["title_id"], "contentVersion": "01.000.000",
                     "localizedParameters": {"en-US": {"titleName": title["title_name"]}}}
            path = publish_health_profile(elf, param, root)
            self.assertEqual(path.name, f"{title['title_id']}_01.000.000.json")
            mods = json.loads(path.read_text())["mods"]
            self.assertEqual(len(mods), 14)
            self.assertEqual([int(m["memory"][0]["offset"], 16) for m in mods], [0x2020, *range(0x2013, 0x2020)])
            defaults = b"BARREL-HEALTH-1\0\0"
            for mod in mods:
                entry = mod["memory"][0]
                self.assertEqual(int(entry["off"], 16), defaults[int(entry["offset"], 16) - 0x2010])
            self.assertEqual(mods[0]["memory"], [{"offset": "2020", "on": "01", "off": "00"}])

    def test_reject_ambiguous_or_protected_flag(self):
        for image in (title_elf(extra_marker=True), title_elf(relro=True), b"corrupt"):
            with self.assertRaises(ValueError):
                health_flag_offset(image)

    def test_title_lookup(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "health"
            include = ROOT / ".deps/SpaceAnimalsRecomp/recomp/runtime"
            subprocess.run(["c++", "-std=c++17", "-I", str(include),
                            str(ROOT / "tests/test_onion_health.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)
