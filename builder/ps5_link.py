"""Compile and sign the PS5 runtime with the open ps5-kit toolchain."""

from __future__ import annotations

import json
import os
import shutil
import subprocess
from pathlib import Path

from builder.title import ROOT
from builder.upstream import ensure_upstream, upstream_dir

SOURCES = (
    "ps5host/src/log.c",
    "ps5host/src/crash.c",
    "ps5host/src/debug.c",
    "ps5host/src/ini.c",
    "ps5host/src/paths.c",
    "ps5host/src/guest.c",
    "ps5host/src/boot.c",
    "ps5host/src/ps5_mem.c",
    "ps5host/src/ps5_video.c",
    "ps5host/src/ps5_pad.c",
    "ps5host/src/ps5_audio.c",
    "ps5host/src/ps5_vulkan.c",
    "ps5host/src/ps5_main.c",
    "runtime/src/memory.c",
    "runtime/src/dispatch.c",
    "runtime/src/shader.c",
    "runtime/src/hid.c",
    "runtime/src/fs.c",
    "runtime/src/svc.c",
    "runtime/src/ipc_hle.c",
    "runtime/src/ipc_svc.c",
    "runtime/src/display_surface.c",
    "runtime/src/present.c",
    "runtime/src/boot.c",
    "runtime/src/blob_load.c",
    "runtime/src/sample_guest.c",
    "games/spaceanimals/entry.c",
    "games/spaceanimals/debug_menu.c",
)


# C++ sources the recompiled guest objects need. They include SpaceAnimalsRecomp's cpu.h and are only
# built when guest objects are linked. fp.cpp is compiled straight from the pinned upstream checkout.
GUEST_ABI_SOURCES = (
    "runtime/src/guest_abi.cpp",
    "games/spaceanimals/gameplay_cheats.cpp",
    "games/spaceanimals/pause_debug.cpp",
    ".deps/SpaceAnimalsRecomp/recomp/runtime/fp.cpp",
)


GUEST_WRAPS = (
    "--wrap=_Z12f_710f6b1430P8CPUState",
    "--wrap=_Z12f_710eb45b90P8CPUState",
    "--wrap=_Z12f_710eba3400P8CPUState",   # native cycle widget created
    "--wrap=_Z12f_710eba36f0P8CPUState",   # native cycle widget tick
    "--wrap=_Z12f_710f737810P8CPUState",   # game text field writer
    "--wrap=_Z12f_710da54080P8CPUState",
    "--wrap=_Z12f_710cfa0ba0P8CPUState",
    "--wrap=_Z12f_710dc33cd0P8CPUState",
    "--wrap=_Z12f_710d514350P8CPUState",
)

class LinkError(Exception):
    pass


# The system loader mapped a ~900 MB text segment and the console powered off before main.
EBOOT_TEXT_LIMIT = 256 * 1024 * 1024

# Undefined names the shell binds when it maps guest.elf. Anything else fails the blob link.
BLOB_BIND = frozenset(
    {
        "rt_call",
        "rt_svc",
        "rt_trap",
        "rt_undefined",
        "rt_unimpl",
        "rt_mrs",
        "rt_msr",
        "rt_set_fpcr",
        "rt_cntvct",
        "rt_cntfrq",
        "rt_tailjump",
        "rt_tailcall",
        "rt_lookup",
        "rt_register_functions",
        "guest_host_delta",
        "barrel_flight_step",
        "barrel_mission_menu_event", "barrel_shortcut_event",
        "barrel_native_adjust", "barrel_native_caption", "barrel_native_revision", "barrel_native_painted",
        "barrel_cheat_mask",
        "barrel_cheat_applied",
        "barrel_aim_sample",
        "barrel_aim_damage",
        "barrel_aim_parts",
        "fclose",
        "fflush",
        "malloc",
        "free",
        "calloc",
        "realloc",
        "memcpy",
        "memset",
        "memmove",
        "memcmp",
        "ldexp",
        "ldexpf",
        "malloc_usable_size",
        "sceKernelAllocateDirectMemoryForApp",
    }
)


def _place(text: str, kit: Path) -> str:
    return text.replace("{kit}", str(kit))


def cflags(sdk: Path, title: dict, staged_include: Path, radv: bool) -> list[str]:
    info = json.loads((sdk / "kit" / "kit.json").read_text(encoding="utf-8"))
    kit = sdk / "kit"
    flags = [_place(flag, kit) for flag in info["target_flags"]]
    flags += [
        "-std=c11",
        "-march=znver2",
        "-ffp-contract=off",
        "-O2",
        "-fno-omit-frame-pointer",
        "-ffunction-sections",
        "-fdata-sections",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-DPS5_TARGET=1",
        f"-DSAR_TITLE_ID=\"{title['title_id']}\"",
        f"-DSAR_TITLE_NAME=\"{title['title_name']}\"",
        f"-DSAR_DATA_DEFAULT=\"/data/{title['data_dir_name']}\"",
        f"-DSAR_INI_NAME=\"{title['ini_name']}\"",
        f"-DSAR_MARKER=\"{title['marker_name']}\"",
        f"-I{ROOT / 'ps5host' / 'include'}",
        f"-I{ROOT / 'games' / 'spaceanimals'}",
        f"-I{ROOT / 'runtime' / 'include'}",
        "-isystem",
        str(staged_include),
    ]
    if not radv:
        flags.append("-DSAR_PS5_NO_RADV=1")
    return flags


def cxx_flags(c_flags: list[str], upstream_runtime: Path) -> list[str]:
    """C flags turned into flags for the C++ guest ABI sources (same target, C++17, upstream headers)."""
    drop = {"-std=c11", "-Werror", "-Wall", "-Wextra"}
    flags = [flag for flag in c_flags if flag not in drop]
    flags += [
        "-std=c++17",
        "-w",
        "-fno-strict-aliasing",
        f"-I{upstream_runtime}",
        "-include",
        str(ROOT / "runtime" / "include" / "guest_delta.h"),
        "-DRECOMP_MEM_OFFSET=guest_host_delta",
    ]
    return flags


def stage_vulkan(dest: Path) -> Path:
    system = Path("/usr/include/vulkan")
    if not (system / "vulkan.h").is_file():
        raise LinkError("missing /usr/include/vulkan/vulkan.h (install libvulkan-dev)")
    dest.mkdir(parents=True, exist_ok=True)
    link = dest / "vulkan"
    if link.is_symlink() or link.exists():
        if link.is_symlink() and link.resolve() == system.resolve():
            return dest
        if link.is_dir() and not link.is_symlink():
            shutil.rmtree(link)
        else:
            link.unlink()
    link.symlink_to(system)
    video = Path("/usr/include/vk_video")
    if video.is_dir():
        vlink = dest / "vk_video"
        if not vlink.exists():
            vlink.symlink_to(video)
    return dest


def _run(cmd: list[str], what: str) -> subprocess.CompletedProcess[str]:
    print(f"[{what}]")
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        tail = (result.stdout + "\n" + result.stderr)[-4000:]
        raise LinkError(f"{what} failed ({result.returncode})\n{tail}")
    return result


def _rsp(path: Path, args: list[str]) -> str:
    lines = []
    for arg in args:
        lines.append('"' + arg.replace("\\", "/").replace('"', '\\"') + '"\n')
    path.write_text("".join(lines), encoding="utf-8")
    return f"@{path}"


def link_runtime(sdk: Path, title: dict, build: Path, radv: bool = True, *, include_guest: bool = True) -> Path:
    kit = sdk / "kit"
    tools = sdk / "tools" / "bin"
    build.mkdir(parents=True, exist_ok=True)
    include = stage_vulkan(build / "include")
    flags = cflags(sdk, title, include, radv)
    game_gpu = radv
    if game_gpu:
        ensure_upstream()
    if game_gpu:
        flags.append("-DSAR_GAME_GPU")
    clang = str(tools / "clang")
    objs: list[str] = []
    for rel in SOURCES:
        src = ROOT / rel
        rel = src.relative_to(ROOT)
        obj = build / (rel.as_posix().replace("/", "_") + ".o")
        _run([clang, *flags, "-c", str(src), "-o", str(obj)], f"cc {src.name}")
        objs.append(str(obj))

    if game_gpu:
        from builder.console_tools import console_objects
        from builder.graphics import game_renderer
        upstream = upstream_dir() / "recomp" / "runtime"
        cpp_flags = cxx_flags(flags, upstream)
        objs.extend(console_objects(clang, sdk, build, upstream.parent, flags, cpp_flags, GUEST_ABI_SOURCES, GUEST_WRAPS))
        objs.extend(game_renderer(clang, cpp_flags, upstream, ROOT, build))
        setup = ROOT / "runtime" / "setup"
        for name in ("sha256.c", "backup.cpp", "prepare.cpp", "menu.cpp"):
            obj = build / (name + ".o")
            compile_flags = flags if name.endswith(".c") else cpp_flags
            _run([clang, *compile_flags, f"-DSAR_INPUT_TITLE=0x{title['game_title_id']}ULL",
                  f"-DSAR_INPUT_VERSION={title['game_version']}u", "-c", str(setup / name),
                  "-o", str(obj)], f"compile setup {name}")
            objs.append(str(obj))

    guest_objs: list[Path] = []
    guest_dir = build.parent / "guest"
    if include_guest and guest_dir.is_dir():
        guest_objs = sorted(guest_dir.glob("*.o"))
        if guest_objs:
            print(
                f"[link] {len(guest_objs)} guest objects stay out of the eboot "
                "(a ~900 MB text segment powered the console off in the system loader)"
            )

    info = json.loads((kit / "kit.json").read_text(encoding="utf-8"))
    link_flags = [_place(flag, kit) for flag in info["link"]["flags"]]
    link_inputs = [_place(flag, kit) for flag in info["link"]["inputs"]]
    if not radv:
        filtered = []
        skip = False
        for item in link_inputs:
            if item == "--whole-archive":
                skip = True
                continue
            if skip:
                if item == "--no-whole-archive":
                    skip = False
                continue
            if "libvulkan_radeon" in item:
                continue
            filtered.append(item)
        link_inputs = filtered

    sdk_lib = kit / "sdk" / "target" / "lib"
    elf = build / "llvm-pie.elf"
    stubs = [
        str(kit / "lib" / "stubs" / "libSceAgc.so"),
        str(kit / "lib" / "stubs" / "libSceAgcDriver.so"),
    ]
    so_libs = sorted(str(sdk_lib / name) for name in os.listdir(sdk_lib) if name.endswith(".so"))
    link_args = [
        "-m", "elf_x86_64",
        "-pie",
        "--eh-frame-hdr",
        "-z", "max-page-size=0x4000",
        "-mllvm", "-emulated-tls",
        "-L", str(kit / "link" / "native"),
        "-T", str(ROOT / "ps5host" / "link" / "ps5-host.ld"),
        *link_flags,
        *(["--wrap=pathconf"] if game_gpu else []),
        "--version-script", str(kit / "link" / "native" / "app-symbols.map"),
        "--exclude-libs=ALL",
        "--gc-sections",
        "-e", "_start",
        f"-Map={build / 'link.map'}",
        "-o", str(elf),
        str(kit / "obj" / "app_crt.o"),
        *objs,
        *([str(sdk_lib / "libc++.a"), str(sdk_lib / "libc++abi.a"), str(sdk_lib / "libunwind.a")] if game_gpu else []),
        *stubs,
        *([str(kit / "lib" / "libzstd.a")] if game_gpu else []),
        *link_inputs,
        "--as-needed",
        *so_libs,
        "--hash-style=gnu",
    ]
    lld = str(tools / "ld.lld")
    rsp = build / "link.rsp"
    _run([lld, _rsp(rsp, link_args)], "link")
    text_bytes = elf_exec_bytes(elf)
    print(f"[link] eboot executable bytes {text_bytes}")
    if text_bytes > EBOOT_TEXT_LIMIT:
        raise LinkError(
            f"eboot executable segment is {text_bytes} bytes, over the {EBOOT_TEXT_LIMIT} byte guard. "
            "The console powered off while its loader mapped a ~900 MB text segment, before any "
            "of our code ran. Guest code is linked into guest.elf and mapped after boot."
        )

    exported = set((kit / "link" / "exported.txt").read_text(encoding="utf-8").split())
    nm = str(tools / "llvm-nm")

    def undefined(kinds: set[str]) -> list[str]:
        out = _run([nm, "-D", "--undefined-only", str(elf)], "nm").stdout
        names = []
        for line in out.splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[0] in kinds:
                names.append(parts[1].split("@")[0])
        return sorted(set(names))

    weak = [name for name in undefined({"w", "v"}) if name not in exported]
    if weak:
        _run([lld, _rsp(rsp, link_args + [f"--defsym={name}=0" for name in weak])], "link-weak")
    missing = [name for name in undefined({"U"}) if name not in exported]
    if missing:
        raise LinkError("unresolved imports not in the kit export list:\n  " + "\n  ".join(missing[:40]))

    native = str(tools / "ps5-native-tool")
    signed_elf = build / "eboot.elf"
    _run(
        [
            native, "link",
            "--in", str(elf),
            "--out", str(signed_elf),
            "--stub-dir", str(sdk_lib),
            "--stub", stubs[0],
            "--stub", stubs[1],
            "--module-sdk", "0x02000009",
            "--companion-sdk", "0x08050001",
            "--file-name", "eboot.elf",
        ],
        "native-link",
    )
    eboot = build / "eboot.bin"
    _run(
        [native, "self", "--sign", "--in", str(signed_elf), "--out", str(eboot), "--magic", "0x1D3D154F"],
        "sign",
    )
    inspect = subprocess.run([native, "self", "--inspect", "--file", str(eboot)], capture_output=True, text=True)
    text = inspect.stdout + inspect.stderr
    print(text.strip())
    if inspect.returncode != 0 or "invalid" in text.lower() or "valid" not in text.lower():
        raise LinkError(f"FSELF inspection failed:\n{text}")
    write_symbols(nm, elf, build / "symbols.txt")
    if guest_objs:
        link_guest_blob(sdk, build, flags, guest_objs)
    return eboot


def elf_exec_bytes(path: Path) -> int:
    """Sum of executable PT_LOAD p_memsz. This is what the PS5 loader maps as code."""
    data = path.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise LinkError(f"{path} is not a little-endian ELF64")
    phoff = int.from_bytes(data[32:40], "little")
    phentsize = int.from_bytes(data[54:56], "little")
    phnum = int.from_bytes(data[56:58], "little")
    if phentsize < 56 or phoff + phnum * phentsize > len(data):
        raise LinkError(f"{path} has a program header the size check cannot read")
    total = 0
    for index in range(phnum):
        off = phoff + index * phentsize
        p_type = int.from_bytes(data[off : off + 4], "little")
        p_flags = int.from_bytes(data[off + 4 : off + 8], "little")
        p_memsz = int.from_bytes(data[off + 40 : off + 48], "little")
        if p_type == 1 and (p_flags & 1):
            total += p_memsz
    return total


def _undefined_names(nm: str, elf: Path) -> list[str]:
    result = subprocess.run([nm, "-u", str(elf)], capture_output=True, text=True)
    names = []
    for line in result.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[-2] in {"U", "w", "v"}:
            names.append(parts[-1].split("@")[0])
    return sorted(set(names))


def link_guest_blob(sdk: Path, build: Path, c_flags: list[str], guest_objs: list[Path]) -> Path:
    """Link the lifted objects into a side ELF. The eboot maps it after the log file is open."""
    kit = sdk / "kit"
    tools = sdk / "tools" / "bin"
    clang = str(tools / "clang")
    lld = str(tools / "ld.lld")
    nm = str(tools / "llvm-nm")
    cxxflags = cxx_flags(c_flags, upstream_dir() / "recomp" / "runtime")
    abi_objs: list[str] = []
    for rel in GUEST_ABI_SOURCES:
        src = ROOT / rel
        if not src.is_file():
            raise LinkError(f"missing {src}; the lift has not fetched SpaceAnimalsRecomp yet")
        obj = build / (Path(rel).as_posix().replace("/", "_") + ".o")
        _run([clang, *cxxflags, "-c", str(src), "-o", str(obj)], f"c++ {src.name}")
        abi_objs.append(str(obj))
    blob = build / "guest.elf"
    # libc++abi pulls pthread and a second copy of the C library. The shell's process
    # already has those. The blob keeps only the compiler builtins and binds the rest
    # to the running eboot when it is mapped.
    builtins = str(kit / "lib" / "libclang_rt.builtins-x86_64.a")
    args = [
        "-m", "elf_x86_64",
        "-shared",
        "-z", "max-page-size=0x4000",
        "-z", "notext",
        "--eh-frame-hdr",
        "--unresolved-symbols=ignore-all",
        *GUEST_WRAPS,
        "-o", str(blob),
        *abi_objs,
        *[str(path) for path in guest_objs],
        builtins,
    ]
    _run([lld, _rsp(build / "guest.rsp", args)], "guest-blob")
    undef = _undefined_names(nm, blob)
    unexpected = [name for name in undef if name not in BLOB_BIND]
    print(f"[guest-blob] {blob.stat().st_size} bytes, undefined ({len(undef)}): {', '.join(undef[:20])}")
    if unexpected:
        raise LinkError(
            "guest blob has undefined symbols the shell cannot bind:\n  " + "\n  ".join(unexpected[:40])
        )
    print(f"[guest-blob] executable bytes {elf_exec_bytes(blob)} (not part of the eboot)")
    return blob


def write_symbols(nm: str, elf: Path, dest: Path) -> None:
    result = subprocess.run([nm, "-n", str(elf)], capture_output=True, text=True)
    lines = []
    for line in result.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[1] in {"T", "t"}:
            lines.append(f"{parts[0]} {parts[2]}\n")
            if len(lines) >= 25000:
                break
    text = "".join(lines)
    if "sar_sym_anchor" not in text:
        raise LinkError("symbols.txt is missing sar_sym_anchor; crash PCs cannot be mapped back to this eboot")
    dest.write_text(text, encoding="utf-8")
