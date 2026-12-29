import _brtools
import brps64_online_labels as online_labels
import struct
import json

ARWING = "5c5397789b00baed"
MISSION = "979e9a3d796a3a78"
CONTROLS = "fb967c0b787c1e70"
GAMEPLAY = "4abebcecd444aef3"
CYCLE_LEVEL = "c5d15a1d-0389-11ee-bc52-5ed8aab988d3"
CYCLE_COMPONENT = "729bf743-587b-11ee-90aa-5ed821ef69d3"
LABEL_COMPONENT = "d576c0d5-7c90-11ee-a886-5ed8aab988d3"
NAMESPACE = bytes.fromhex("c369c201b71745c9830a008e64fece07")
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



def copy_json(value):
    if isinstance(value, dict):
        return {k:copy_json(v) for k,v in value.items()}
    if isinstance(value, list):
        return [copy_json(v) for v in value]
    return value

def row_guid(name):
    b = bytearray(_brtools.sha1_bytes(NAMESPACE + name.encode())[:16])
    b[6] = (b[6] & 15) | 80
    b[8] = (b[8] & 63) | 128
    h=b.hex()
    return "-".join((h[:8],h[8:12],h[12:16],h[16:20],h[20:]))

def entities(entity):
    yield entity
    for child in entity.get("children", []):
        yield from entities(child)


def named(document, name):
    root = document["segments"][0]["exported_objects"][0]["entities"]
    return next(e for top in root for e in entities(top) if e.get("name") == name)


def option_row(source, index):
    label, _, _, row = ROWS[index]
    entity = copy_json(source)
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
            "guid": row_guid(f"{row}/{field}"),
            "component": copy_json(ref), "field_name": field, "value_storage": value,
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



def make_overlay(archive):
    wanted = {ARWING, MISSION, CONTROLS, GAMEPLAY, *online_labels.ASSETS}
    magic, count, str_size = struct.unpack("<4sII", archive.read(0,12))
    if magic != b"VZIP" or count > 1000000 or str_size > 32 << 20:
        raise ValueError("Unexpected native menu asset table")
    table = archive.read(12, count * TABLE.size)
    strings = archive.read(12 + len(table), str_size)
    matches = {}
    for key, stamp, off, packed, size, mode, hashed in TABLE.iter_unpack(table):
        end = strings.find(b"\0", key)
        if key >= len(strings) or end < key:
            raise ValueError("Invalid asset name")
        if end-key == 16:
            name = strings[key:end].decode("ascii", "ignore")
            if name in wanted:
                matches[name] = (off, packed, size, mode)
    if matches.keys() != wanted:
        raise ValueError("Native debug menu assets missing")
    docs = {name: json.loads(archive.package(matches[name])) for name in sorted(wanted)}
    edits = {
        ARWING: patch_level(docs[ARWING], docs, "Toggle_Panel_Row2", 0, 1),
        MISSION: patch_level(docs[MISSION], docs, "Sliders_Panel_Row3", 1, 5),
        GAMEPLAY: patch_level(docs[GAMEPLAY], docs, "options_gameplay_Panel_Row2", 5, 6),
    }
    edits.update(online_labels.build_edits(docs))
    by_offset = {matches[name][0]: [] for name in edits}
    for i, (_, _, off, _, _, _, _) in enumerate(TABLE.iter_unpack(table)):
        if off in by_offset:
            by_offset[off].append(i)
    ranges=[]
    tail=archive.size
    for name,data in edits.items():
        old,capacity,_,_=matches[name]
        # Mode 0 stores plain bytes. Every VZIP asset begins on a 16-byte boundary.
        if len(data) <= capacity:
            pos = old
            ranges.append((pos, data, archive.read(pos, len(data))))
        else:
            pos = (tail + 15) & ~15
            ranges.append((tail, bytes(pos - tail) + data, b""))
            tail = pos + len(data)
        for i in by_offset[old]:
            start=TABLE.size*i+8
            entry=struct.pack("<QQQI", pos, len(data), len(data), 0)
            ranges.append((12+start,entry,table[start:start+len(entry)]))
    ranges.sort()
    header=HEADER.pack(MAGIC, archive.size, len(ranges), MENU_REVISION)
    index=bytearray()
    payload=bytearray()
    base=len(header)+len(ranges)*RECORD.size
    for pos,new,original in ranges:
        checksum=_brtools.crc32(original) if original else 0
        index.extend(RECORD.pack(pos,len(new),base+len(payload),checksum,bool(original)))
        payload.extend(new)
    _brtools.save_overlay(header+index+payload)
    return len(header)+len(index)+len(payload)
