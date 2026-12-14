"""Generate the OnionHEN menu from Barrel Roll's linked gameplay controls."""

import csv
import json
import struct
from pathlib import Path

MARKER = b"BARREL-HEALTH-1\0"


def health_flag_offset(elf: bytes) -> int:
    if elf[:6] != b"\x7fELF\x02\x01":
        raise ValueError("Expected a little-endian ELF64 game image")
    phoff, = struct.unpack_from("<Q", elf, 32)
    phsize, header_count = struct.unpack_from("<HH", elf, 54)
    if phsize < 56 or phoff + header_count * phsize > len(elf):
        raise ValueError("Invalid game program headers")
    headers = [struct.unpack_from("<IIQQQQQQ", elf, phoff + i * phsize) for i in range(header_count)]
    bases = [vaddr for kind, _, _, vaddr, *_ in headers if kind == 1]
    matches = []
    for kind, flags, offset, address, _, size, _, _ in headers:
        if kind != 1 or flags & 7 != 6:
            continue
        end = offset + size
        if end > len(elf):
            raise ValueError("Truncated writable game segment")
        pos = elf.find(MARKER, offset, end)
        while pos >= 0:
            flag = pos + len(MARKER)
            vaddr = address + flag - offset
            protected = any(k == 0x6474e552 and vaddr - len(MARKER) < va + mem and va < vaddr + 1
                            for k, _, _, va, _, _, mem, _ in headers)
            if flag < end and elf[flag] == 0 and not protected:
                matches.append(vaddr - min(bases))
            pos = elf.find(MARKER, pos + 1, end)
    if len(matches) != 1:
        raise ValueError(f"Expected one writable Infinite Health flag, found {len(matches)}")
    return matches[0]


def publish_health_profile(elf: Path, param: dict, directory: Path) -> Path:
    definitions = Path(__file__).resolve().parents[1] / "games/spaceanimals/cheats.def"
    entries = [
        next(csv.reader([line.removeprefix("CHEAT(").removesuffix(")")], skipinitialspace=True))
        for line in definitions.read_text().splitlines() if line.startswith("CHEAT(")
    ]
    if not entries or len({entry[0] for entry in entries}) != len(entries):
        raise ValueError("Expected one distinct definition per Barrel Roll cheat")
    defaults = MARKER + bytes(1)
    slots = [int(entry[3]) for entry in entries]
    if len(set(slots)) != len(slots) or any(slot < 0 or slot >= len(defaults) for slot in slots):
        raise ValueError("Cheat definitions must use distinct bytes in the game's control record")
    base = health_flag_offset(elf.read_bytes()) - len(MARKER)
    title_id, version = param["titleId"], param["contentVersion"]
    profile = {
        "name": param["localizedParameters"]["en-US"]["titleName"],
        "id": title_id,
        "version": version,
        "process": "eboot.bin",
        "mods": [
            {"name": label, "hint": hint, "type": "checkbox",
             "memory": [{"offset": f"{base + slots[index]:X}", "on": "01", "off": f"{defaults[slots[index]]:02X}"}]}
            for index, (_, label, hint, _) in enumerate(entries)
        ],
        "credits": ["Glenn & Codex"],
    }
    directory.mkdir(parents=True, exist_ok=True)
    path = directory / f"{title_id}_{version}.json"
    path.write_text(json.dumps(profile, indent=2) + "\n", encoding="utf-8")
    return path
