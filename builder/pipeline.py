from __future__ import annotations

import json
import shutil
from pathlib import Path

from builder.identify import identify_dump
from builder.nup import Nup
from builder.package import assemble
from builder.ps5_link import link_runtime
from builder.sdk import ensure_sdk
from builder.title import console_data_root, console_title_root, load_title
from builder.upstream import (
    preparer_steps,
    publish_guest_objects,
    publish_shaders,
    run_preparer,
    upstream_dir,
)


def plan_steps(lift: bool, shaders: bool) -> list[str]:
    steps = [
        f"identify the .nup (title id and update {load_title()['game_version_name']}; .xci is rejected, nothing is decrypted)",
        "extract exefs and romfs into the data folder (a file whose SHA-256 already matches is skipped)",
    ]
    if lift or shaders:
        names = ",".join(preparer_steps(lift, shaders))
        steps.append(
            "run SpaceAnimalsRecomp preparer steps "
            + names
            + " with the PS5 clang wrapper as RECOMP_CXX; the upstream executable link and GPU pipeline precompile are not run"
        )
    if lift:
        steps.append("copy guest objects from the preparer into out/guest when recompiler finished")
    if shaders:
        steps.append("copy translated SPIR-V and its binding metadata into the data folder shader-cache")
    steps.append("compile, link and sign the PS5 runtime (eboot.bin)")
    steps.append("write the loose title folder and the data folder")
    return steps


def extract_game(nup_path: Path, dest: Path, title: dict) -> list[Path]:
    want = int(title["game_title_id"], 16)
    written: list[Path] = []
    with Nup(nup_path) as nup:
        matched = [c for c in nup.contents if c.title_id == want and c.kind in (0, 1)
                   and c.version <= int(title["game_version"])]
        matched.sort(key=lambda c: (c.kind, c.version))
        for content in matched:
            index = nup.contents.index(content)
            print(f"extract {content.label} ({len(content.files)} files)")
            written.extend(nup.extract(dest, index))
    return written


def find_nso(exefs: Path) -> list[Path]:
    found = []
    if not exefs.is_dir():
        return found
    for path in sorted(exefs.iterdir()):
        if not path.is_file():
            continue
        with path.open("rb") as fh:
            if fh.read(4) == b"NSO0":
                found.append(path)
    return found


def build_product(
    *,
    nup: Path | None,
    out: Path,
    sdk: Path | None,
    radv: bool,
    lift: bool,
    shaders: bool,
    jobs: int,
    storage: str,
    download_sdk: bool,
    force_lift: bool = False,
) -> tuple[Path, Path, int]:
    title = load_title()
    out.mkdir(parents=True, exist_ok=True)
    data_dir = out / title["data_dir_name"]
    title_dir = out / title["title_id"]
    status = 0
    if nup is not None:
        free_gb = shutil.disk_usage(out).free / (1 << 30)
        if free_gb < 50:
            print(
                f"warning: {free_gb:.0f} GiB free on the build disk. "
                "A 32 GB .nup plus the lift wants about 80 GiB free in the WSL disk."
            )
        report = identify_dump(nup, title)
        print(
            f"dump {report.path.name}: title {report.title_id:016X} versions {report.versions}"
        )
        extract_game(nup, data_dir / "game", title)
        nsos = find_nso(data_dir / "game" / "exefs")
        print(f"NSO modules: {len(nsos)}")
        if lift and not nsos:
            print("LIFT INCOMPLETE: exefs has no NSO0 module, so nothing was recompiled")
            status = 2
            lift = False
        if lift or shaders:
            sdk_path = ensure_sdk(str(sdk) if sdk else None, download=download_sdk)
            steps = preparer_steps(lift, shaders)
            try:
                run_preparer(nup, sdk_path, steps, jobs, force=force_lift)
            except RuntimeError as exc:
                print(f"LIFT INCOMPLETE: {exc}")
                status = 2
            tree = upstream_dir()
            if lift:
                copied = publish_guest_objects(tree, out / "guest")
                print(f"guest objects copied: {copied}")
            if shaders:
                copied = publish_shaders(tree, data_dir / "shader-cache")
                print(f"shader pairs copied: {copied}")
    sdk_path = ensure_sdk(str(sdk) if sdk else None, download=download_sdk)
    build = out / "build"
    include_game = nup is not None
    eboot = link_runtime(sdk_path, title, build, radv=radv, include_guest=include_game)
    blob = build / "guest.elf"
    if include_game and blob.is_file():
        data_dir.mkdir(parents=True, exist_ok=True)
        shutil.copy2(blob, data_dir / "guest.elf")
        print(f"guest blob: {blob.stat().st_size} bytes -> {data_dir / 'guest.elf'}")
    template = json.loads((sdk_path / "kit" / "title" / "sce_sys" / "param.json").read_text(encoding="utf-8-sig"))
    assemble(
        title,
        title_dir,
        data_dir,
        eboot,
        sdk_path / "kit" / "title" / "sce_module" / "libc.prx",
        template,
        build / "symbols.txt",
        storage=storage,
        include_game_data=include_game,
    )
    archive = data_dir / "game" / "romfs" / "data.zip"
    if include_game and archive.is_file():
        from builder.native_debug_rows import write_overlay
        write_overlay(archive, data_dir / "game" / "romfs_override" / "mission-rows.bin")
    # Discard this title's obsolete generated profile in a reused build directory.
    param = json.loads((title_dir / "sce_sys" / "param.json").read_text(encoding="utf-8"))
    old_profile = out / "OnionHEN" / "cheats" / f"{param['titleId']}_{param['contentVersion']}.json"
    old_profile.unlink(missing_ok=True)
    print(f"title folder: {title_dir}")
    print(f"data folder:  {data_dir}")
    print(f"console title: {console_title_root(title, storage)}")
    print(f"console data:  {console_data_root(title, storage)}")
    return title_dir, data_dir, status
