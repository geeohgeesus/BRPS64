from __future__ import annotations

import hashlib
import os
import shutil
import subprocess
from pathlib import Path

from builder.title import ROOT, load_title

REQUIRED = (
    "tools/bin/clang",
    "tools/bin/ld.lld",
    "tools/bin/llvm-nm",
    "tools/bin/ps5-native-tool",
    "kit/kit.json",
    "kit/lib/libvulkan_radeon.ps5.a",
    "kit/title/sce_module/libc.prx",
    "kit/title/sce_sys/param.json",
    "kit/obj/app_crt.o",
    "kit/link/native/ps5-pie.ld",
    "kit/link/native/app-symbols.map",
    "kit/link/exported.txt",
    "kit/sdk/target/lib/libps5platform.a",
)


class SdkError(Exception):
    pass


def default_sdk_dir() -> Path:
    return ROOT / ".deps" / "ps5-kit"


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def validate_sdk(path: Path) -> Path:
    path = path.expanduser().resolve()
    missing = [rel for rel in REQUIRED if not (path / rel).is_file()]
    if missing:
        raise SdkError(f"PS5 kit at {path} is missing: {', '.join(missing)}")
    return path


def ensure_sdk(explicit: str | None = None, download: bool = True) -> Path:
    if explicit:
        return validate_sdk(Path(explicit))
    env = os.environ.get("SAR_PS5_SDK", "").strip()
    if env:
        return validate_sdk(Path(env))
    dest = default_sdk_dir()
    if (dest / "kit" / "kit.json").is_file():
        return validate_sdk(dest)
    if not download:
        raise SdkError("PS5 kit not found. Pass --sdk or set SAR_PS5_SDK.")
    title = load_title()
    dest.parent.mkdir(parents=True, exist_ok=True)
    archive = dest.parent / "ps5-kit-v1.tar.zst"
    url = title["sdk_url"]
    print(f"downloading {url}")
    subprocess.run(["curl", "-fL", "--retry", "3", "-o", str(archive), url], check=True)
    got = _sha256(archive)
    if got != title["sdk_sha256"]:
        raise SdkError(f"PS5 kit hash {got} != {title['sdk_sha256']}")
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True)
    subprocess.run(["tar", "--zstd", "-xf", str(archive), "-C", str(dest)], check=True)
    if not (dest / "kit" / "kit.json").is_file():
        # Some archives wrap one directory. Flatten a single top-level folder.
        kids = [p for p in dest.iterdir() if p.is_dir()]
        if len(kids) == 1 and (kids[0] / "kit" / "kit.json").is_file():
            for child in kids[0].iterdir():
                child.rename(dest / child.name)
    return validate_sdk(dest)


def sha256_file(path: Path) -> str:
    return _sha256(path)
