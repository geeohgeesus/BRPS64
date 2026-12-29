"""Generate the game's shader cache from the selected backup's verified VZIP asset archive."""
import struct

import _brtools
import glsl
import nvshader

RECORD = struct.Struct("<IIQQQII")
PACKAGE_MAGIC = b"\x91\x68\x86\x19"
MAX_PACKAGE = 32 << 20
BLOCK_BYTES = 65536


class Archive:
    def __init__(self, size):
        self.size = size
        self.start = -1
        self.window = b""
        self.table = None

    def read(self, offset, size):
        if offset < 0 or size < 0 or size > self.size - offset:
            raise ValueError("Asset range falls outside the verified archive")
        # The menu overlay walks the same index immediately after shader prep.
        if self.table is not None and offset == 12 and size == len(self.table):
            return self.table
        within = offset - self.start
        if 0 <= within and within + size <= len(self.window):
            return self.window[within:within + size]
        if size <= 1024:
            self.start = offset
            self.window = _brtools.read_archive(offset, min(32768, self.size - offset))
            if len(self.window) < size:
                raise OSError("Short asset read")
            return self.window[:size]
        data = _brtools.read_archive(offset, size)
        if len(data) != size:
            raise OSError("Short asset read")
        return data

    def entries(self):
        magic, count, strings = struct.unpack("<4sII", self.read(0, 12))
        if magic != b"VZIP" or count > 1000000 or strings > 32 << 20:
            raise ValueError("Unrecognized asset index")
        data = self.read(12, count * RECORD.size)
        self.table = data
        start = 12 + len(data) + strings
        if start > self.size:
            raise ValueError("Invalid asset index size")
        unique = set()
        for key, stamp, offset, packed, length, mode, hashed in RECORD.iter_unpack(data):
            if length < 0x18 + 0xe0 or packed == 0:
                continue
            if offset < start or packed > self.size - offset:
                raise ValueError("Invalid asset entry range")
            if mode not in (0, 1) or (mode == 0 and packed != length):
                raise ValueError("Unsupported asset encoding")
            unique.add((offset, packed, length, mode))
        return sorted(unique)

    def scan_headers(self, entries):
        """Read nearby headers together, without 32 KiB per isolated asset."""
        i = 0
        while i < len(entries):
            start = entries[i][0]
            end = start + min(48, entries[i][1])
            j = i + 1
            while j < len(entries):
                offset, packed, _, _ = entries[j]
                last = offset + min(48, packed)
                if offset - end > 16384 or last - start > 131072:
                    break
                end = max(end, last)
                j += 1
            data = _brtools.read_archive(start, end - start)
            if len(data) != end - start:
                raise OSError("Short shader header read")
            self.start, self.window = start, data
            # Keep the local slice valid even if reading a package replaces the window.
            for k in range(i, j):
                entry = entries[k]
                at = entry[0] - start
                yield entry, data[at:at + min(48, entry[1])]
            i = j

    def starts_with_package(self, entry, head=None):
        offset, packed, length, mode = entry
        if head is None:
            head = self.read(offset, min(48, packed))
        if not mode:
            return head[:4] == PACKAGE_MAGIC
        if len(head) < 8:
            return False
        flag, = struct.unpack_from("<I", head)
        size = flag & 0x7fffffff
        expected = min(BLOCK_BYTES, length)
        if not size or size > packed - 4 or size > BLOCK_BYTES + 512:
            return False
        if flag >> 31 or size == expected:
            return head[4:8] == PACKAGE_MAGIC
        literals = head[4] >> 4
        p = 5
        if literals == 15:
            while p < len(head) and head[p] == 255:
                p += 1
            p += 1
        if literals >= 4 and p + 4 <= min(len(head), size + 4):
            return head[p:p + 4] == PACKAGE_MAGIC
        try:
            return _brtools.lz4_dict(self.read(offset + 4, size), expected, b"")[:4] == PACKAGE_MAGIC
        except ValueError:
            return False

    def package(self, entry):
        offset, packed, length, mode = entry
        if length > MAX_PACKAGE or packed > MAX_PACKAGE + (MAX_PACKAGE // 256):
            raise ValueError("Shader package exceeds the supported size")
        raw = self.read(offset, packed)
        if mode == 0:
            return raw
        data = bytearray()
        pos = 0
        while len(data) < length:
            if pos + 4 > packed:
                raise ValueError("Truncated shader block header")
            flag, = struct.unpack_from("<I", raw, pos)
            pos += 4
            size = flag & 0x7fffffff
            expected = min(BLOCK_BYTES, length - len(data))
            if not size or pos + size > packed or size > BLOCK_BYTES + 512:
                raise ValueError("Truncated shader block")
            block = raw[pos:pos + size]
            if flag >> 31 or size == expected:
                if len(block) != expected:
                    raise ValueError("Incorrect raw shader block size")
                data.extend(block)
            else:
                data.extend(_brtools.lz4_dict(block, expected, bytes(data[-BLOCK_BYTES:])))
            pos += size
        return data


def build_menu(archive_size):
    import brps64_overlay
    brps64_overlay.make_overlay(Archive(archive_size))


def extract_stage(data):
    if len(data) < 24 or data[:4] != PACKAGE_MAGIC:
        raise ValueError("Unexpected shader package")
    code_size, ctl_size = struct.unpack_from("<II", data, 4)
    ctl_offset = 24 + code_size
    if ctl_size < 0x64 or ctl_offset + ctl_size > len(data):
        return None
    control = data[ctl_offset:ctl_offset + ctl_size]
    if struct.unpack_from("<I", control)[0] != nvshader.CTL_MAGIC:
        return None
    size, = struct.unpack_from("<I", control, 0x38)
    if size < 4 or size > code_size:
        raise ValueError("Invalid shader code length")
    low, high = struct.unpack_from("<II", control, 0x40)
    constants = bytes(data[24 + low:24 + high]) if size <= low <= high <= code_size and high - low <= 65536 else b""
    return nvshader.Stage(bytes(control), bytes(data[24:24 + size]), cb1=constants)


def compile_stage(stage):
    if _brtools.have_shader(stage.hash):
        return 1
    try:
        source, emitter = glsl.translate(stage)
    except glsl.Unsupported as exc:
        _brtools.unsupported_shader(stage.hash, stage.kind, str(exc))
        return 0
    return 1 if _brtools.save_shader(stage.hash, stage.kind, source, glsl.metadata(emitter)) else -1


def compile_runtime(expected, control, code, constants):
    if len(control) not in (0xe0, 0x100) or not 4 <= len(code) <= MAX_PACKAGE or len(constants) > 65536:
        raise ValueError("Invalid runtime shader lengths")
    stage = nvshader.Stage(control, code, cb1=constants)
    if stage.code_size != len(code) or stage.hash != expected:
        raise ValueError("Runtime shader identity does not match the registered program")
    if stage.kind not in ("vert", "frag", "comp"):
        return 0
    return compile_stage(stage)


def build(size, game_directory=None):
    if game_directory is not None:
        from brps64_render_profile import ps5_render_settings
        source = _brtools.read_render_settings(game_directory + "/romfs/veclipse_build.cvar")
        _brtools.save_render_settings(ps5_render_settings(source))
    archive = Archive(size)
    entries = archive.entries()
    seen = set()
    success = unsupported = errors = packages = 0
    for index, (entry, header) in enumerate(archive.scan_headers(entries)):
        if index % 128 == 0:
            _brtools.progress("Processing shaders", index, len(entries))
        if not archive.starts_with_package(entry, header):
            continue
        stage = extract_stage(archive.package(entry))
        if stage is None:
            continue
        packages += 1
        if stage.kind not in ("vert", "frag", "comp") or stage.hash in seen:
            continue
        seen.add(stage.hash)
        status = compile_stage(stage)
        success += status == 1
        unsupported += status == 0
        errors += status < 0
    _brtools.progress("Processing shaders", len(entries), len(entries))
    import brps64_overlay
    brps64_overlay.make_overlay(archive)
    return success, unsupported, errors, packages
