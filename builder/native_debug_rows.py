"""Build the mission debug rows from the user's 1.2.0 game assets."""
import copy
import ctypes
import ctypes.util
import json
from pathlib import Path
import struct
import uuid
import zlib

from builder import online_labels

ARWING = "5c5397789b00baed"
MISSION = "979e9a3d796a3a78"
CONTROLS = "fb967c0b787c1e70"
GAMEPLAY = "4abebcecd444aef3"
CYCLE_LEVEL = "c5d15a1d-0389-11ee-bc52-5ed8aab988d3"
CYCLE_COMPONENT = "729bf743-587b-11ee-90aa-5ed821ef69d3"
LABEL_COMPONENT = "d576c0d5-7c90-11ee-a886-5ed8aab988d3"
NAMESPACE = uuid.UUID("c369c201-b717-45c9-830a-008e64fece07")
TABLE = struct.Struct("<IIQQQII")
RECORD = struct.Struct("<QIIII")
HEADER = struct.Struct("<8sQII")
MAGIC = b"BRROWS1\0"
MENU_REVISION = online_labels.REVISION
ROWS = (
    ("Infinite Wingman Health", CONTROLS, "Controls_Button_Combos_prefab", 6),
    ("Render Resolution", GAMEPLAY, "options_gameplay_rumble_prefab", 2),
    ("TV Output Resolution", GAMEPLAY, "options_gameplay_camera_rotation", 3),
    ("TV Refresh Rate", GAMEPLAY, "options_gameplay_reticle", 4),
    ("Frame Target", GAMEPLAY, "options_gameplay_focus_fire", 5),
    ("Language (next launch)", CONTROLS, "Controls_YAxis_prefab", 7),
)


def lz4():
    library = ctypes.CDLL(ctypes.util.find_library("lz4") or "liblz4.so.1")
    library.LZ4_decompress_safe_usingDict.argtypes = [
        ctypes.c_char_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int,
        ctypes.c_char_p, ctypes.c_int,
    ]
    library.LZ4_compress_HC.argtypes = [
        ctypes.c_char_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    ]
    return library


def unpack(data, size, mode):
    if mode == 0 and len(data) == size:
        return data
    if mode != 1:
        raise ValueError("Unknown UI asset compression")
    codec = lz4()
    output = bytearray()
    cursor = 0
    while len(output) < size:
        flag, = struct.unpack_from("<I", data, cursor)
        cursor += 4
        packed = flag & 0x7fffffff
        block = data[cursor:cursor + packed]
        cursor += packed
        length = min(65536, size - len(output))
        if len(block) != packed:
            raise ValueError("Truncated UI asset")
        if flag >> 31 or packed == length:
            if len(block) != length:
                raise ValueError("Invalid stored UI block")
            output.extend(block)
        else:
            dest = ctypes.create_string_buffer(length)
            tail = bytes(output[-65536:])
            result = codec.LZ4_decompress_safe_usingDict(block, dest, packed, length, tail, len(tail))
            if result != length:
                raise ValueError("Could not decompress UI asset")
            output.extend(dest.raw)
    return bytes(output)


def pack(data):
    codec = lz4()
    result = bytearray()
    for start in range(0, len(data), 65536):
        block = data[start:start + 65536]
        dest = ctypes.create_string_buffer(len(block) + len(block) // 255 + 16)
        n = codec.LZ4_compress_HC(block, dest, len(block), len(dest), 12)
        if 0 < n < len(block):
            result += struct.pack("<I", n) + dest.raw[:n]
        else:
            result += struct.pack("<I", len(block) | 0x80000000) + block
    return bytes(result)


def entities(entity):
    yield entity
    for child in entity.get("children", []):
        yield from entities(child)


def named(document, name):
    root = document["segments"][0]["exported_objects"][0]["entities"]
    return next(e for top in root for e in entities(top) if e.get("name") == name)


def option_row(source, index):
    label, _, _, row = ROWS[index]
    entity = copy.deepcopy(source)
    prefab = next(c for c in entity["components"] if c.get("level") == CYCLE_LEVEL)
    entity = {key: entity[key] for key in ("vtable", "name", "guid")}
    entity["components"] = [prefab]
    # Prefab component references are relative to the level instance. Keep the
    # editor's matching instance GUID and path hash so its native timelines resolve.
    original = prefab["prefab_overrides"]
    def target(guid):
        return next(x["component"] for x in original if x["component"]["guid"] == guid)
    label_ref, cycle_ref = target(LABEL_COMPONENT), target(CYCLE_COMPONENT)
    def override(ref, field, value):
        return {
            "vtable": original[0]["vtable"],
            "guid": str(uuid.uuid5(NAMESPACE, f"{row}/{field}")),
            "component": copy.deepcopy(ref), "field_name": field, "value_storage": value,
        }
    def string(value):
        return {"type": "k_vm_type_string", "string_value": value}
    on = {"type": "k_vm_type_bool", "bool_value": True}
    prefab["prefab_overrides"] = [
        override(label_ref, "text", string(label)),
        override(label_ref, "force_uppercase", on),
        override(cycle_ref, "allow_horizontal_selection_wrap", on),
        override(cycle_ref, "allow_vertical_selection_wrap", on),
        override(cycle_ref, "use_string_list_instead_of_loc", on),
        override(cycle_ref, "string_cycle_options",
                 {"type": "k_vm_type_list", "list_handle": [string("Previous"), string("Current"), string("Next")]}),
        override(cycle_ref, "current_choice_option", {"type": "k_vm_type_int", "int_value": 1}),
        override(cycle_ref, "_set_default_value_on_create", {"type": "k_vm_type_bool"}),
        override(cycle_ref, "debug_offset", {"type": "k_vm_type_float", "float_value": -9410.0 - row}),
    ]
    return entity


def patch_level(document, sources, panel, start, end):
    target = named(document, panel)
    additions = []
    for i in range(start, end):
        _, key, entity, _ = ROWS[i]
        additions.append(option_row(named(sources[key], entity), i))
    target["children"].extend(additions)
    # The layout hugs its native children. Keep the longer lists inside the
    # same safe area with the original row height, font and touch targets.
    layout = target["components"][0]
    if layout.get("layout_type") != "k_vgui_layout_kind_vertical":
        raise ValueError("Unexpected native debug layout")
    if panel != "options_gameplay_Panel_Row2":
        layout.setdefault("inter_item_spacing", {})["y"] = 8.0
    if CYCLE_LEVEL not in document["imports"]:
        document["imports"].append(CYCLE_LEVEL)
    document["segments"][0]["size"] += 8192 * len(additions)
    return json.dumps(document, separators=(",", ":"), ensure_ascii=False).encode()


def write_overlay(archive: Path, destination: Path):
    wanted = (ARWING, MISSION, CONTROLS, GAMEPLAY, *online_labels.ASSETS)
    with archive.open("rb") as src:
        magic, count, string_size = struct.unpack("<4sII", src.read(12))
        if magic != b"VZIP" or count > 1000000 or string_size > 32 * 1024 * 1024:
            raise ValueError("Expected the 1.2.0 VZIP asset table")
        table = src.read(TABLE.size * count)
        strings = src.read(string_size)
        by_name = {}
        by_offset = {}
        for i, (key, stamp, offset, packed, size, mode, hashed) in enumerate(TABLE.iter_unpack(table)):
            name = strings[key:strings.index(0, key)].decode()
            by_offset.setdefault(offset, []).append(i)
            if name in wanted:
                by_name[name] = (offset, packed, size, mode)
        documents = {}
        for name in wanted:
            offset, packed, size, mode = by_name[name]
            src.seek(offset)
            documents[name] = json.loads(unpack(src.read(packed), size, mode))
        edits = {ARWING: patch_level(documents[ARWING], documents, "Toggle_Panel_Row2", 0, 1),
                 MISSION: patch_level(documents[MISSION], documents, "Sliders_Panel_Row3", 1, 5),
                 GAMEPLAY: patch_level(documents[GAMEPLAY], documents, "options_gameplay_Panel_Row2", 5, 6)}
        edits.update(online_labels.build_edits(documents))
        base_size = archive.stat().st_size
        tail = base_size
        ranges = []
        for name, data in edits.items():
            old, capacity, _, _ = by_name[name]
            encoded = pack(data)
            mode = 1 if len(encoded) < len(data) else 0
            if mode == 0:
                encoded = data
            if unpack(encoded, len(data), mode) != data:
                raise ValueError("The generated native menu failed its round trip")
            if len(encoded) <= capacity:
                pos = old
                src.seek(pos)
                ranges.append((pos, encoded, src.read(len(encoded))))
            else:
                pos = (tail + 15) & ~15
                ranges.append((tail, bytes(pos - tail) + encoded, b""))
                tail = pos + len(encoded)
            for i in by_offset[old]:
                pos_in_index = 12 + TABLE.size * i + 8
                new_fields = struct.pack("<QQQI", pos, len(encoded), len(data), mode)
                start = TABLE.size * i + 8
                ranges.append((pos_in_index, new_fields, table[start:start+len(new_fields)]))
        ranges.sort()
    header = HEADER.pack(MAGIC, base_size, len(ranges), MENU_REVISION)
    directory = bytearray()
    payload = bytearray()
    offset = len(header) + len(ranges) * RECORD.size
    for position, new, original in ranges:
        original_crc = zlib.crc32(original) if original else 0
        directory += RECORD.pack(position, len(new), offset + len(payload), original_crc, bool(original))
        payload += new
    result = header + directory + payload
    destination.parent.mkdir(parents=True, exist_ok=True)
    temporary = destination.with_suffix(".tmp")
    temporary.write_bytes(result)
    temporary.replace(destination)
    return len(result)
