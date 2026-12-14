"""Pin and call SpaceAnimalsRecomp. The game dump stays on the user's machine."""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import stat
import subprocess
import sys
import zipfile
from pathlib import Path

from builder.title import ROOT, load_title


def upstream_dir() -> Path:
    return ROOT / ".deps" / "SpaceAnimalsRecomp"


def ensure_upstream(repo: str | None = None, commit: str | None = None) -> Path:
    title = load_title()
    repo = repo or title["upstream_repo"]
    commit = commit or title["upstream_commit"]
    dest = upstream_dir()
    if not (dest / "recomp" / "recomp.py").is_file():
        if dest.exists():
            subprocess.run(["rm", "-rf", str(dest)], check=True)
        dest.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["git", "init", str(dest)], check=True)
        subprocess.run(["git", "-C", str(dest), "remote", "add", "origin", repo], check=True)
        subprocess.run(["git", "-C", str(dest), "fetch", "--depth", "1", "origin", commit], check=True)
        subprocess.run(["git", "-C", str(dest), "checkout", "--detach", "FETCH_HEAD"], check=True)
    head = subprocess.check_output(["git", "-C", str(dest), "rev-parse", "HEAD"], text=True).strip()
    if head != commit:
        raise RuntimeError(f"upstream HEAD {head} != pinned {commit}")
    return dest


def write_cxx_wrapper(path: Path, clang: Path, sdk: Path) -> Path:
    info = json.loads((sdk / "kit" / "kit.json").read_text(encoding="utf-8"))
    kit = str(sdk / "kit")
    flags = [flag.replace("{kit}", kit) for flag in info["target_flags"]]
    include = str(ROOT / "runtime" / "include" / "guest_delta.h")
    flags += [
        "-march=znver2",
        "-ffp-contract=off",
        "-fno-omit-frame-pointer",
        "-include",
        include,
        "-DRECOMP_MEM_OFFSET=guest_host_delta",
    ]
    script = (
        "#!/usr/bin/env python3\n"
        "import subprocess, sys\n"
        f"clang = {str(clang)!r}\n"
        f"flags = {flags!r}\n"
        "args = []\n"
        "it = iter(sys.argv[1:])\n"
        "for arg in it:\n"
        "    if arg == '-target':\n"
        "        next(it, None)\n"
        "        continue\n"
        "    if arg.startswith('--target='):\n"
        "        continue\n"
        "    if arg in ('-march=x86-64-v3', '-march=x86-64-v2', '-march=x86-64'):\n"
        "        args.append('-march=znver2')\n"
        "        continue\n"
        "    args.append(arg)\n"
        "cmd = [clang, '-target', 'x86_64-sie-ps5', *flags, *args]\n"
        "raise SystemExit(subprocess.call(cmd))\n"
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(script, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IEXEC)
    return path


LIFT_MODULES = (
    ("zstandard", "0.25.0"),
    ("lz4", "4.4.5"),
    ("capstone", "5.0.7"),
)


def load_pins() -> dict:
    return json.loads((ROOT / "config" / "pins.json").read_text(encoding="utf-8"))


def _capstone_major() -> int:
    import capstone

    got = capstone.cs_version()
    return got[0] if isinstance(got, tuple) else int(got)


def lift_module_report() -> list[str]:
    lines = []
    for name, pinned in LIFT_MODULES:
        try:
            if name == "lz4":
                __import__("lz4.block")
            module = __import__(name)
        except ImportError:
            lines.append(f"{name} MISSING (pinned {pinned})")
            continue
        version = getattr(module, "__version__", "?")
        mark = "ok" if str(version) == pinned else f"have {version}, pinned {pinned}"
        if name == "capstone" and _capstone_major() < 5:
            mark = f"major {_capstone_major()} is too old (need 5.x, pinned {pinned})"
        lines.append(f"{name} {version} {mark}")
    return lines


def require_lift_modules() -> None:
    missing = []
    for name, pinned in LIFT_MODULES:
        try:
            if name == "lz4":
                __import__("lz4.block")
            else:
                __import__(name)
        except ImportError:
            missing.append(f"{name}=={pinned}")
            continue
        if name == "capstone" and _capstone_major() < 5:
            missing.append(f"capstone=={pinned} (found major {_capstone_major()})")
    if missing:
        raise RuntimeError(
            "the lift needs Python modules that are not installed: "
            + ", ".join(missing)
            + ". From the source tree, with the virtualenv activated: "
            "python3 -m pip install -r requirements-lift.txt"
        )


def ensure_glslang() -> Path:
    pins = load_pins()["glslang"]
    dest = ROOT / ".deps" / "glslang"
    found = list(dest.rglob("glslangValidator"))
    if found:
        return found[0]
    dest.parent.mkdir(parents=True, exist_ok=True)
    archive = dest.parent / "glslang-16.6.0-linux-x86_64-release.zip"
    print(f"downloading {pins['url']}", flush=True)
    subprocess.run(["curl", "-fL", "--retry", "3", "-o", str(archive), pins["url"]], check=True)
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    if digest != pins["sha256"]:
        raise RuntimeError(f"glslang hash {digest} != {pins['sha256']}")
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True)
    with zipfile.ZipFile(archive) as zf:
        zf.extractall(dest)
    found = list(dest.rglob("glslangValidator"))
    if not found:
        raise RuntimeError(f"glslangValidator not found in {dest}")
    found[0].chmod(found[0].stat().st_mode | stat.S_IEXEC)
    return found[0]


def preparer_steps(lift: bool, shaders: bool) -> list[str]:
    steps: list[str] = []
    if lift:
        # images unpacks the NSO into the flat image recompiler reads. lier and pipelines
        # build the Linux/Windows executable and are not part of this eboot.
        steps += ["verifier", "extraire", "images", "recompiler"]
    if shaders:
        steps.append("shaders")
    return steps


def publish_guest_objects(tree: Path, guest: Path) -> int:
    mark = tree / "recomp" / "build" / "full" / ".preparation" / "recompiler.ok"
    src = tree / "recomp" / "build" / "full"
    if not mark.is_file() or not src.is_dir():
        return 0
    if guest.exists():
        shutil.rmtree(guest)
    guest.mkdir(parents=True)
    count = 0
    for obj in sorted(src.glob("*/*.o")):
        target = guest / f"{obj.parent.name}__{obj.name}"
        shutil.copy2(obj, target)
        count += 1
    return count


def publish_shaders(tree: Path, cache_dir: Path) -> int:
    src = tree / "recomp" / "build" / "full" / "shader_cache"
    if not src.is_dir():
        return 0
    shaders = sorted(src.glob("*.spv"))
    pairs = [(spv, spv.with_suffix(".meta")) for spv in shaders]
    for _, metadata in pairs:
        if not metadata.is_file():
            raise FileNotFoundError(f"Missing binding metadata for translated shader {metadata.stem}")
    cache_dir.mkdir(parents=True, exist_ok=True)
    for pair in pairs:
        for file in pair:
            shutil.copy2(file, cache_dir / file.name)
    return len(pairs)


def run_preparer(nup: Path, sdk: Path, steps: list[str], jobs: int, force: bool = False) -> None:
    require_lift_modules()
    env = os.environ.copy()
    if "shaders" in steps:
        glslang = ensure_glslang()
        env["RECOMP_GLSLANG"] = str(glslang)
        print(f"glslang {glslang}", flush=True)
    tree = ensure_upstream()
    wrapper = write_cxx_wrapper(ROOT / "build" / "ps5-cxx", sdk / "tools" / "bin" / "clang", sdk)
    # A source checkout has no bundled outils/. This switch tells preparer.py to use
    # the Python and the compiler we pass in, instead of stopping as an incomplete install.
    env["RECOMP_CXX"] = str(wrapper)
    env["RECOMP_OUTILS_DU_PC"] = "1"
    env["RECOMP_PLATFORM"] = "ps5"
    cmd = [
        sys.executable,
        "-u",
        str(tree / "recomp" / "launcher" / "preparer.py"),
        "--copie",
        str(nup),
        "--fils",
        str(max(1, jobs)),
        "--etapes",
        ",".join(steps),
    ]
    if force:
        cmd.append("--forcer")
    print(" ".join(cmd), flush=True)
    print(
        "recompiler keeps finished batches (object .key stamps) and finished steps "
        "(.deps/SpaceAnimalsRecomp/recomp/build/full/.preparation/*.ok). "
        "Run the same command again to resume. This step is the long one.",
        flush=True,
    )
    result = subprocess.run(cmd, cwd=tree, env=env)
    if result.returncode != 0:
        raise RuntimeError(
            "SpaceAnimalsRecomp did not finish these steps: "
            + ",".join(steps)
            + ". Finished steps and compiled batches were kept. "
            + "Run the same command again to resume. "
            + "The lines printed above are the log. "
            + "The upstream executable link and the GPU pipeline precompile are not run: "
            + "this tree's runtime is what the eboot links."
        )
