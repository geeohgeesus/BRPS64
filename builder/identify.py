from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path

from builder.nup import Nup, NupError
from builder.title import load_title


class DumpError(Exception):
    pass


@dataclass
class DumpReport:
    path: Path
    title_id: int
    versions: list[int]
    patch_index: int


def _looks_like_xci(head: bytes) -> bool:
    return len(head) >= 0x104 and head[0x100:0x104] == b"HEAD"


def identify_dump(path: str | Path, title: dict | None = None) -> DumpReport:
    title = title or load_title()
    path = Path(path)
    if not path.is_file():
        raise DumpError(f"dump not found: {path}")
    with path.open("rb") as fh:
        head = fh.read(0x120)
    if path.suffix.lower() == ".xci" or _looks_like_xci(head):
        raise DumpError(
            "This is a game-card image (.xci). The builder does not decrypt cards. "
            f"Point it at the decrypted .nup of update {title['game_version_name']}, the same file "
            "SpaceAnimalsRecomp accepts."
        )
    if head[:4] != b"NUP\x01":
        raise DumpError(f"{path} is neither an NUP nor a recognized .xci header")
    want = int(title["game_title_id"], 16)
    need = int(title["game_version"])
    try:
        nup = Nup(path)
    except NupError as exc:
        raise DumpError(str(exc)) from exc
    try:
        matched = [c for c in nup.contents if c.title_id == want]
        if not matched:
            found = ", ".join(f"{c.title_id:016X}" for c in nup.contents) or "none"
            raise DumpError(
                f"NUP title id is {found}, expected {want:016X} ({title['game_version_name']})"
            )
        versions = sorted({c.version for c in matched})
        if need not in versions:
            raise DumpError(
                f"NUP has version(s) {versions}, expected update {title['game_version_name']} "
                f"(v{need}). Include the update in the same .nup."
            )
        patch_index = next(i for i, c in enumerate(nup.contents) if c.title_id == want and c.version == need)
        return DumpReport(path, want, versions, patch_index)
    finally:
        nup.close()
