from __future__ import annotations

import json
import os
import shutil
import tempfile
from pathlib import Path

from builder.artwork import write_home_backgrounds, write_icon
from builder.render_profile import ps5_render_settings
from builder.title import ROOT, console_data_root


def copy_notices(destination: Path) -> None:
    shutil.copytree(ROOT / "licenses", destination / "licenses")
    for relative in ("NOTICE.md", "LICENSE", "runtime/setup/PIT-STOP-LICENSE.txt",
                     "runtime/graphics/boost_context/LICENSE_1_0.txt"):
        path = destination / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / relative, path)


def render_param(template: dict, title: dict) -> dict:
    param = json.loads(json.dumps(template))
    param["titleId"] = title["title_id"]
    param["conceptId"] = title["concept_id"]
    param["contentId"] = title["content_id"]
    # Same Fat/Slim pool the Bananza port uses on this console: 12,016 MiB DMEM, 720 MiB flexible.
    param["attribute3"] = 0x140040
    param.setdefault("kernel", {})["flexibleMemorySize"] = int(title["flexible_memory_size"])
    param["localizedParameters"] = {
        "defaultLanguage": "en-US",
        "en-US": {"titleName": title["title_name"]},
    }
    param.setdefault("applicationCategoryType", 0)
    param.setdefault("applicationDrmType", "free")
    major, minor, patch = map(int, title["app_version"].split("."))
    param["contentVersion"] = f"{major:02d}.{minor:03d}.{patch:03d}"
    param.setdefault("masterVersion", "01.00")
    return param


def default_ini(title: dict) -> str:
    port = int(title["debug_port"])
    return (
        "# First-boot settings. debug=0 closes the TCP port.\n"
        "# allow_crash_test=1 permits the debug command CRASHTEST CONFIRM.\n"
        "debug=1\n"
        f"debug_port={port}\n"
        "allow_crash_test=0\n"
        "log_heartbeat=1\n"
    )


def publish_render_settings(data_dir: Path) -> None:
    """Select the game's portable render path while preserving the extracted settings."""
    game = data_dir / "game"
    name = "veclipse_build.cvar"
    source = game / "romfs" / name
    if not source.is_file():
        return
    contents = ps5_render_settings(source.read_bytes())
    output = game / "romfs_override" / name
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.is_file() and output.read_bytes() == contents:
        return
    with tempfile.NamedTemporaryFile(dir=output.parent, delete=False) as f:
        tmp = Path(f.name)
        try:
            f.write(contents)
        except BaseException:
            f.close()
            tmp.unlink(missing_ok=True)
            raise
    try:
        os.replace(tmp, output)
    finally:
        tmp.unlink(missing_ok=True)


def assemble(
    title: dict,
    title_dir: Path,
    data_dir: Path,
    eboot: Path,
    libc: Path,
    param_template: dict,
    symbols: Path,
    storage: str = "/data",
    cover: tuple[int, int] = (3840, 2160),
    *,
    include_game_data: bool = True,
) -> None:
    if title_dir.exists():
        shutil.rmtree(title_dir)
    sce_sys = title_dir / "sce_sys"
    sce_mod = title_dir / "sce_module"
    sce_sys.mkdir(parents=True)
    sce_mod.mkdir(parents=True)
    shutil.copy2(eboot, title_dir / "eboot.bin")
    shutil.copy2(libc, sce_mod / "libc.prx")
    param = render_param(param_template, title)
    (sce_sys / "param.json").write_text(json.dumps(param, indent=2) + "\n", encoding="utf-8")
    write_icon(sce_sys / "icon0.png")
    write_home_backgrounds(sce_sys, *cover)
    copy_notices(title_dir / "legal")
    root = console_data_root(title, storage)
    (title_dir / title["marker_name"]).write_text(root + "\n", encoding="utf-8")
    if symbols.is_file():
        shutil.copy2(symbols, title_dir / "symbols.txt")
    if not include_game_data:
        return

    for part in (
        "logs",
        "save",
        "mods",
        "shader-cache",
        "mesa-cache",
        "game/exefs",
        "game/romfs",
    ):
        (data_dir / part).mkdir(parents=True, exist_ok=True)
    publish_render_settings(data_dir)
    ini = data_dir / title["ini_name"]
    if not ini.exists():
        ini.write_text(default_ini(title), encoding="utf-8")
    if symbols.is_file():
        shutil.copy2(symbols, data_dir / "symbols.txt")
