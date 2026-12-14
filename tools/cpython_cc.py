"""Cross-compiler driver for CPython's configure probes and static PS5 build."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main(args):
    default = Path(__file__).resolve().parents[1] / ".deps/ps5-kit"
    sdk = Path(os.environ.get("BRPS64_PS5_KIT", default)).resolve()
    kit = sdk / "kit"
    compiler = sdk / "tools/bin/clang"
    common = [flag.replace("{kit}", str(kit))
              for flag in json.loads((kit / "kit.json").read_text())["target_flags"]]
    common.extend(["-fPIC", "-O2", "-ffunction-sections", "-fdata-sections"])
    if any(flag in args for flag in ("-E", "-c", "-S", "--version", "--help", "-v", "-dM")):
        return subprocess.call([compiler, *common, *args])
    if any(flag in args for flag in ("-V", "-qversion", "-version")):
        return 1

    # Configure links small probes against the console's import libraries.
    # The kit supplies GNU-flavor LLD separately from the target clang driver.
    output = "a.out"
    objects = []
    link_flags = []
    compile_flags = [flag for flag in args if flag.startswith(("-D", "-U", "-I", "-f", "-O", "-Wno-", "-std="))]
    with tempfile.TemporaryDirectory() as temp:
        remaining = iter(args)
        for arg in remaining:
            if arg == "-o":
                output = next(remaining)
            elif arg.endswith((".c", ".S", ".s")):
                obj = Path(temp) / f"source-{len(objects)}.o"
                result = subprocess.run([compiler, *common, *compile_flags, "-c", arg, "-o", obj])
                if result.returncode:
                    return result.returncode
                objects.append(obj)
            elif arg.endswith((".o", ".a", ".so")):
                objects.append(arg)
            elif arg.startswith("-Wl,"):
                link_flags.extend(arg[4:].split(","))
            elif arg.startswith(("-l", "-L")) and arg != "-lm":
                link_flags.append(arg)
        if not objects:
            return 1
        return subprocess.call([
            sdk / "tools/bin/ld.lld", "-m", "elf_x86_64", "-pie", "-e", "main",
            "--allow-shlib-undefined", "-L" + str(kit / "sdk/target/lib"), "-o", output,
            *objects, *link_flags, "--start-group", "-lc", "-lSceLibcInternal", "-lkernel",
            kit / "lib/libclang_rt.builtins-x86_64.a", "--end-group",
        ])


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
