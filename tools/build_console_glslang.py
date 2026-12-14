"""Cross-compile glslang and its default resource limits for the PS5 player."""

import argparse
import json
import os
from pathlib import Path
import shlex
import subprocess


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True, help="glslang 16.6.0 source")
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--prefix", type=Path, required=True, help="Destination for target headers and libraries")
    parser.add_argument("--kit", type=Path, default=root / ".deps/ps5-kit")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    args = parser.parse_args()
    sdk = args.kit.resolve()
    kit = sdk / "kit"
    target = json.loads((kit / "kit.json").read_text())["target_flags"]
    flags = [flag.replace("{kit}", str(kit)) for flag in target]
    flags.extend(["-fPIC", "-ffunction-sections", "-fdata-sections"])
    subprocess.run([
        "cmake", "-G", "Ninja", "-S", args.source.resolve(), "-B", args.build,
        "-DCMAKE_SYSTEM_NAME=FreeBSD", "-DCMAKE_SYSTEM_PROCESSOR=x86_64",
        "-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY", "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_C_COMPILER={sdk}/tools/bin/clang", f"-DCMAKE_CXX_COMPILER={sdk}/tools/bin/clang",
        "-DCMAKE_C_COMPILER_TARGET=x86_64-sie-ps5", "-DCMAKE_CXX_COMPILER_TARGET=x86_64-sie-ps5",
        f"-DCMAKE_C_FLAGS={shlex.join(flags)}", f"-DCMAKE_CXX_FLAGS={shlex.join(flags)}",
        "-DGLSLANG_TESTS=OFF", "-DENABLE_GLSLANG_BINARIES=OFF", "-DENABLE_OPT=OFF",
        "-DENABLE_PCH=OFF", "-DBUILD_EXTERNAL=OFF", "-DGLSLANG_ENABLE_INSTALL=ON",
        f"-DCMAKE_INSTALL_PREFIX={args.prefix.resolve()}",
    ], check=True)
    subprocess.run(["cmake", "--build", args.build, "--parallel", str(args.jobs)], check=True)
    subprocess.run(["cmake", "--install", args.build], check=True)


if __name__ == "__main__":
    main()
