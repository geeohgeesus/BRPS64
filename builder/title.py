from __future__ import annotations

import json
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TITLE_PATH = ROOT / "config" / "title.json"


def load_title(path: Path | None = None) -> dict:
    data = json.loads((path or TITLE_PATH).read_text(encoding="utf-8"))
    content_id = data["content_id"]
    if len(content_id) != 36:
        raise ValueError(f"content_id must be 36 characters, got {len(content_id)}: {content_id}")
    title_id = data["title_id"]
    if not (len(title_id) == 9 and title_id.startswith("PPSA") and title_id[4:].isdigit()):
        raise ValueError(f"unsupported title id {title_id}")
    if data["concept_id"] != title_id[4:]:
        raise ValueError("concept_id must be the five digits of title_id")
    return data


def console_data_root(title: dict, storage: str = "/data") -> str:
    storage = "/" + storage.strip().strip("/")
    return f"{storage}/{title['data_dir_name']}"


def console_title_root(title: dict, storage: str = "/data") -> str:
    storage = "/" + storage.strip().strip("/")
    return f"{storage}/homebrew/{title['title_id']}"
