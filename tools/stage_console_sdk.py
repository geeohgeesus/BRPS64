"""Stage the open-source target libraries used to build the PS5 player."""

import argparse
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

from builder.console_tools import stdlib_sources
from builder.package import copy_notices

ROOT = Path(__file__).resolve().parents[1]


def build_llvm_bridge(sdk, llvm_src, llvm_build, output):
    includes = [llvm_src / "llvm/include", llvm_build / "include", llvm_src / "clang/include",
                llvm_build / "tools/clang/include", llvm_src / "lld/include"]
    kit = sdk / "kit"
    flags = [s.replace("{kit}", str(kit)) for s in json.loads((kit / "kit.json").read_text())["target_flags"]]
    flags += ["-std=c++17", "-O2", "-fno-rtti", "-fno-exceptions", "-fPIC",
              *(f"-I{path}" for path in includes)]
    libraries = sorted(p for p in (llvm_build / "lib").glob("*.a")
                       if p.name.startswith(("libLLVM", "libclang", "liblld")))
    if not (llvm_build / "lib/liblldELF.a").is_file():
        raise FileNotFoundError(f"Missing PS5 LLD libraries in {llvm_build}")
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        build = Path(tmp)
        objects = []
        for name in ("compile", "link"):
            obj = build / (name + ".o")
            subprocess.run([sdk / "tools/bin/clang", *flags, "-c", ROOT / f"compiler/{name}.cpp", "-o", obj],
                           check=True)
            objects.append(obj)
        relocatable = build / "compiler.o"
        subprocess.run([sdk / "tools/bin/ld.lld", "-r", "-m", "elf_x86_64", "-o", relocatable, *objects,
                        "--start-group", *libraries, "--end-group"], check=True)
        # Only the embedded compiler uses these POSIX adaptations. The rest
        # of the player keeps its usual platform libc bindings.
        symbols = ("fork", "getcwd", "isatty", "setsid", "statfs", "wait4")
        rename = [arg for name in symbols for arg in ("--redefine-sym", f"{name}=brps64_compiler_{name}")]
        subprocess.run(["objcopy", *rename, relocatable, output], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kit", type=Path, default=ROOT / ".deps/ps5-kit")
    parser.add_argument("--cpython-source", type=Path, required=True)
    parser.add_argument("--cpython-build", type=Path, required=True)
    parser.add_argument("--glslang-include", type=Path, required=True,
                        help="Include directory containing glslang/Public")
    parser.add_argument("--glslang-lib", type=Path, required=True)
    parser.add_argument("--llvm-source", type=Path, help="Pit Stop's patched llvm-project source")
    parser.add_argument("--llvm-build", type=Path, help="LLVM 21.1.8 build targeting the PS5")
    parser.add_argument("--compiler-object", type=Path, help="Reuse a previously built BRPS64 LLVM bridge")
    parser.add_argument("--out", type=Path, default=ROOT / ".deps/console-sdk")
    args = parser.parse_args()
    if not args.compiler_object and not (args.llvm_source and args.llvm_build):
        parser.error("Supply --llvm-source and --llvm-build, or --compiler-object.")
    dest = args.out.resolve()
    if dest.exists():
        parser.error(f"Output directory already exists: {dest}")
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        stage = Path(tmp) / "console-sdk"
        lib = stage / "lib"
        include = stage / "include"
        lib.mkdir(parents=True)
        include.mkdir()
        for name in ("libglslang.a", "libglslang-default-resource-limits.a"):
            shutil.copyfile(args.glslang_lib / name, lib / name)
        shutil.copytree(args.glslang_include / "glslang", include / "glslang",
                        ignore=shutil.ignore_patterns("*.o", "__pycache__"))
        shutil.copyfile(args.cpython_build / "libpython3.12.a", lib / "libpython3.12.a")
        shutil.copyfile(args.cpython_build / "pyconfig.h", include / "pyconfig.h")
        for rel in ("Include", "Modules/_hacl"):
            shutil.copytree(args.cpython_source / rel, stage / "cpython" / rel,
                            ignore=shutil.ignore_patterns("__pycache__", "*.pyc", "*.o", "*.so", "test", "tests"))
        for source in stdlib_sources(args.cpython_source):
            output = stage / "cpython" / source.relative_to(args.cpython_source)
            output.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, output)
        bridge = lib / "native-compile-link.o"
        if args.compiler_object:
            shutil.copyfile(args.compiler_object, bridge)
        else:
            build_llvm_bridge(args.kit.resolve(), args.llvm_source.resolve(), args.llvm_build.resolve(), bridge)
        copy_notices(stage / "legal")
        stage.rename(dest)
    print(f"Staged the console developer SDK in {dest}")


if __name__ == "__main__":
    main()
