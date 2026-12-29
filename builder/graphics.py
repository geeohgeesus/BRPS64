"""Build the pinned game renderer with the console Vulkan presentation adapter."""
import os
from pathlib import Path
import shutil
import subprocess

from builder.artwork import write_boot_image
from builder.controller_prompts import write_prompt_header


def game_renderer(compiler, flags, upstream: Path, root: Path, build: Path) -> list[str]:
    adapter = root / "runtime" / "graphics"
    staged = build / "game-graphics"
    staged.mkdir(parents=True, exist_ok=True)
    write_prompt_header(staged / "sar_prompt_images.h")
    source = upstream / "os"
    patch_env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(staged.parent.resolve()))
    for key in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE"):
        patch_env.pop(key, None)
    names = ["svc_bsd.cpp", "hle_audio.cpp", "hle_os.cpp", "hle_gfx.cpp", "nvn_cmd.cpp", "nvn_exec.cpp", "nvn_gpu.cpp", "vk_render.cpp"]
    # vk_render.h includes nvn_exec.h beside itself. Stage both so every
    # translation unit uses the same element storage for command submissions.
    for name in [*names, "nvn_exec.h", "vk_render.h"]:
        shutil.copyfile(source / name, staged / name)
        patch = adapter / (name + ".patch")
        if patch.is_file():
            subprocess.run(["git", "apply", "--check", str(patch)], cwd=staged, check=True, env=patch_env)
            subprocess.run(["git", "apply", str(patch)], cwd=staged, check=True, env=patch_env)
    # Quoted includes in the staged NVN sources resolve the POSIX adapter first.
    shutil.copyfile(adapter / "sar_gpu_platform.h", staged / "plat_linux.h")
    include = ["-I" + str(upstream / "third_party"), *flags, "-I" + str(adapter),
               "-I" + str(source), "-I" + str(root / "runtime" / "src"), "-I" + str(root / "runtime" / "include")]
    hook_list = root / "games" / "spaceanimals" / "hooks.txt"
    main_offsets = [int(parts[1], 0) for line in hook_list.read_text().splitlines()
                    if len(parts := line.split()) == 2 and parts[0] == "main"]
    if len(main_offsets) != 1:
        raise ValueError("Expected one engine coroutine entry in the game hook list")
    include.append(f"-DSAR_ENGINE_COROUTINE_OFFSET={main_offsets[0]:#x}ull")
    # The console runs the x86-64 SysV implementation on the app's own stacks.
    include.append("-DSAR_FIBER_FCONTEXT")
    target = flags[flags.index("-target") + 1]
    objects = []
    write_boot_image(staged / "brps64-background.bgra")
    from builder.language_art import write_language_art
    write_language_art(staged / "brps64-language.bin")
    artwork = staged / "boot_image.o"
    subprocess.run([compiler, "-target", target, "-c", str((adapter / "boot_image.S").resolve()),
                    "-o", str(artwork.resolve())], cwd=staged, check=True)
    objects.append(str(artwork))
    for symbol in ("make", "jump"):
        asm = adapter / "boost_context" / f"{symbol}_x86_64_sysv_elf_gas.S"
        obj = staged / (asm.name + ".o")
        subprocess.run([compiler, "-target", target, "-c", str(asm), "-o", str(obj)], check=True)
        objects.append(str(obj))
    sources = [staged / name for name in names] + [adapter / "bridge.cpp", adapter / "audio_adapter.cpp", adapter / "optional.cpp"]
    for src in sources:
        obj = staged / (src.name + ".o")
        subprocess.run([compiler, *include, "-c", str(src), "-o", str(obj)], check=True)
        objects.append(str(obj))
    return objects
