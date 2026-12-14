"""Reader and synthetic writer for the decrypted NUP container.

The layout is the one SpaceAnimalsRecomp documents in tools/nup.py: a TOC of
already-decrypted files. This module does not decrypt anything.
"""

from __future__ import annotations

import hashlib
import struct
import subprocess
import threading
from dataclasses import dataclass, field
from pathlib import Path


class NupError(Exception):
    pass


@dataclass
class NupFile:
    name: str
    size: int
    offset: int
    stored: int
    sha256: bytes
    compressed: bool


@dataclass
class NupContent:
    title_id: int
    version: int
    kind: int
    root: int
    exefs: int
    romfs: int
    files: list[tuple[str, NupFile]] = field(default_factory=list)

    @property
    def label(self) -> str:
        kind = "base" if self.kind == 0 else "patch"
        return f"{kind}_v{self.version}"


@dataclass
class _Dir:
    name: str
    child_start: int
    child_count: int


class Nup:
    def __init__(self, path: str | Path):
        self.path = Path(path)
        self._fh = self.path.open("rb")
        head = self._fh.read(0x80)
        if len(head) < 0x80 or head[:4] != b"NUP\x01":
            raise NupError(f"{self.path} is not an NUP file")
        toc_off = struct.unpack_from("<I", head, 0x08)[0]
        toc_size = struct.unpack_from("<Q", head, 0x10)[0]
        self._fh.seek(toc_off)
        toc = self._fh.read(toc_size)
        if len(toc) < 0x30 or toc[:4] != b"TOC\x01":
            raise NupError("NUP table of contents is missing")
        _ver, n_dirs = struct.unpack_from("<II", toc, 4)
        n_files, str_off, str_size = struct.unpack_from("<QQQ", toc, 0x10)
        n_contents = struct.unpack_from("<I", head, 0x48)[0]
        strings = toc[str_off : str_off + str_size]

        def name_at(off: int, length: int) -> str:
            return strings[off : off + length].decode("utf-8")

        pos = 0x30
        raw_contents = []
        for _ in range(n_contents):
            tid, root, exefs, romfs, version, kind, _pad, moff, msize = struct.unpack_from(
                "<QIIIIIIQQ", toc, pos
            )
            raw_contents.append((tid, root, exefs, romfs, version, kind, moff, msize))
            pos += 0x40
        dirs: list[_Dir] = []
        for _ in range(n_dirs):
            off, length, start, count = struct.unpack_from("<IIII", toc, pos)
            dirs.append(_Dir(name_at(off, length), start, count))
            pos += 0x18
        files: list[NupFile] = []
        for _ in range(n_files):
            off, length, size, data_off, stored = struct.unpack_from("<IIQQQ", toc, pos)
            sha = toc[pos + 0x20 : pos + 0x40]
            comp = struct.unpack_from("<Q", toc, pos + 0x40)[0]
            files.append(
                NupFile(name_at(off, length), size, data_off, stored, sha, bool(comp))
            )
            pos += 0x50
        n_children = sum(d.child_count for d in dirs)
        children = list(struct.unpack_from(f"<{n_children}I", toc, pos)) if n_children else []
        self._dirs = dirs
        self._files = files
        self._children = children
        self.contents: list[NupContent] = []
        for tid, root, exefs, romfs, version, kind, _moff, _msize in raw_contents:
            content = NupContent(tid, version, kind, root, exefs, romfs)
            content.files = list(self._walk(root, ""))
            self.contents.append(content)

    def close(self) -> None:
        self._fh.close()

    def __enter__(self) -> Nup:
        return self

    def __exit__(self, *exc: object) -> None:
        self.close()

    def _walk(self, directory: int, prefix: str):
        info = self._dirs[directory]
        start = info.child_start
        for child in self._children[start : start + info.child_count]:
            if child < len(self._dirs):
                yield from self._walk(child, prefix + self._dirs[child].name + "/")
            else:
                info_file = self._files[child - len(self._dirs)]
                yield prefix + info_file.name, info_file

    def extract(self, dest: Path, content_index: int) -> list[Path]:
        dest = Path(dest)
        written: list[Path] = []
        skipped = 0
        files = self.contents[content_index].files
        for index, (rel, info) in enumerate(files, 1):
            if info.size > 64 * (1 << 30):
                raise NupError(f"{rel} claims an unreasonable size")
            target = dest / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            if target.is_file() and target.stat().st_size == info.size and _sha256_file(target) == info.sha256:
                skipped += 1
                written.append(target)
                continue
            if index == 1 or index % 200 == 0 or info.size >= (64 << 20):
                print(f"extract {index}/{len(files)} {rel} ({info.size} bytes)", flush=True)
            digest = hashlib.sha256()
            total = 0
            partial = target.with_suffix(target.suffix + ".part")
            with partial.open("wb") as out:
                if info.compressed:
                    total = _stream_zstd(self._fh, info, out, digest)
                else:
                    self._fh.seek(info.offset)
                    left = info.stored
                    while left:
                        chunk = self._fh.read(min(8 << 20, left))
                        if not chunk:
                            raise NupError(f"{rel} ended early")
                        left -= len(chunk)
                        out.write(chunk)
                        digest.update(chunk)
                        total += len(chunk)
            if total != info.size:
                partial.unlink(missing_ok=True)
                raise NupError(f"{rel} decompressed to {total} bytes, TOC says {info.size}")
            if digest.digest() != info.sha256:
                partial.unlink(missing_ok=True)
                raise NupError(f"{rel} SHA-256 does not match the TOC")
            partial.replace(target)
            written.append(target)
        print(f"extract done {len(written)} files, {skipped} already matched the TOC", flush=True)
        return written


def _sha256_file(path: Path) -> bytes:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.digest()


def _stream_zstd(fh, info: NupFile, out, digest) -> int:
    fh.seek(info.offset)
    left = info.stored
    proc = subprocess.Popen(
        ["zstd", "-d", "-c"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
    )
    assert proc.stdin and proc.stdout

    def feed() -> None:
        nonlocal left
        assert proc.stdin
        try:
            while left:
                chunk = fh.read(min(8 << 20, left))
                if not chunk:
                    break
                left -= len(chunk)
                proc.stdin.write(chunk)
        finally:
            proc.stdin.close()

    thread = threading.Thread(target=feed)
    thread.start()
    total = 0
    while True:
        chunk = proc.stdout.read(1 << 20)
        if not chunk:
            break
        out.write(chunk)
        digest.update(chunk)
        total += len(chunk)
    thread.join()
    rc = proc.wait()
    if proc.stdout:
        proc.stdout.close()
    if rc != 0:
        raise NupError(f"zstd failed while expanding {info.name}")
    return total


def build_nup(contents: list[dict]) -> bytes:
    """Build a small NUP. Each content is title_id, version, kind, files=[(path, bytes, compressed)]."""
    dirs: list[dict] = []
    files: list[dict] = []
    children: list[int] = []

    def add_dir(name: str) -> int:
        dirs.append({"name": name, "child_start": 0, "child_count": 0, "kids": []})
        return len(dirs) - 1

    payloads: list[tuple[int, bytes]] = []
    content_meta = []
    for content in contents:
        root = add_dir("")
        folders = {"": root}
        for rel, data, compressed in content["files"]:
            parts = rel.split("/")
            parent = ""
            for part in parts[:-1]:
                key = parent + "/" + part if parent else part
                if key not in folders:
                    folders[key] = add_dir(part)
                    dirs[folders[parent]]["kids"].append(("d", folders[key]))
                parent = key
            raw = bytes(data)
            stored = _zstd(raw) if compressed else raw
            files.append(
                {
                    "name": parts[-1],
                    "size": len(raw),
                    "stored": stored,
                    "sha": hashlib.sha256(raw).digest(),
                    "compressed": bool(compressed),
                }
            )
            payloads.append((len(files) - 1, stored))
            dirs[folders[parent]]["kids"].append(("f", len(files) - 1))
        content_meta.append((content, root, folders))

    for directory in dirs:
        directory["child_start"] = len(children)
        for kind, idx in directory["kids"]:
            if kind == "d":
                children.append(idx)
            else:
                children.append(idx + len(dirs))
        directory["child_count"] = len(directory["kids"])

    blob = bytearray()
    offsets: dict[str, tuple[int, int]] = {}

    def intern(text: str) -> tuple[int, int]:
        if text not in offsets:
            offsets[text] = (len(blob), len(text.encode()))
            blob.extend(text.encode())
        return offsets[text]

    for directory in dirs:
        intern(directory["name"])
    for info in files:
        intern(info["name"])

    # Layout inside the TOC, then fill string offsets once the prefix length is known.
    prefix = 0x30 + 0x40 * len(content_meta) + 0x18 * len(dirs) + 0x50 * len(files) + 4 * len(children)
    strings = bytes(blob)
    toc = bytearray(prefix + len(strings))
    toc[0:4] = b"TOC\x01"
    struct.pack_into("<III", toc, 4, len(content_meta), len(dirs), 0)
    struct.pack_into("<QQQQ", toc, 0x10, len(files), prefix, len(strings), 0)
    pos = 0x30
    for content, root, folders in content_meta:
        exefs = folders.get("exefs", root)
        romfs = folders.get("romfs", root)
        struct.pack_into(
            "<QIIIIIIQQ",
            toc,
            pos,
            int(content["title_id"]),
            root,
            exefs,
            romfs,
            int(content["version"]),
            int(content["kind"]),
            0,
            0,
            0,
        )
        pos += 0x40
    for directory in dirs:
        off, length = offsets[directory["name"]]
        struct.pack_into(
            "<IIII",
            toc,
            pos,
            off,
            length,
            directory["child_start"],
            directory["child_count"],
        )
        pos += 0x18
    # File payloads follow the header and TOC. Offsets are absolute.
    data = bytearray()
    data_start = (0x80 + len(toc) + 15) & ~15
    file_at = []
    for _idx, stored in payloads:
        data.extend(bytes((-len(data)) % 16))
        file_at.append(data_start + len(data))
        data.extend(stored)
    for index, info in enumerate(files):
        off, length = offsets[info["name"]]
        struct.pack_into("<IIQQQ", toc, pos, off, length, info["size"], file_at[index], len(info["stored"]))
        toc[pos + 0x20 : pos + 0x40] = info["sha"]
        struct.pack_into("<QQ", toc, pos + 0x40, 1 if info["compressed"] else 0, 0)
        pos += 0x50
    if children:
        struct.pack_into(f"<{len(children)}I", toc, pos, *children)
    toc[prefix:] = strings

    header = bytearray(0x80)
    header[0:4] = b"NUP\x01"
    struct.pack_into("<HHI", header, 4, 0x80, 1, 0x80)
    struct.pack_into("<Q", header, 0x10, len(toc))
    header[0x18:0x38] = hashlib.sha256(toc).digest()
    total = data_start + len(data)
    struct.pack_into("<QQ", header, 0x38, data_start, total)
    struct.pack_into("<I", header, 0x48, len(content_meta))
    return bytes(header) + bytes(toc) + bytes(data_start - 0x80 - len(toc)) + bytes(data)


def _zstd(raw: bytes) -> bytes:
    proc = subprocess.run(["zstd", "-c"], input=raw, capture_output=True, check=False)
    if proc.returncode != 0:
        raise NupError(proc.stderr.decode("utf-8", "replace") or "zstd failed")
    return proc.stdout
