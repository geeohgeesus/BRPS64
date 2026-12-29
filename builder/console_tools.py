"""Build the PS5's embedded translation tools from project and upstream sources."""

from __future__ import annotations

import hashlib
import json
import marshal
from pathlib import Path
import shutil
import subprocess
import sys

from builder.title import ROOT


def stdlib_sources(cpython: Path) -> list[Path]:
    stdlib = cpython / "Lib"
    standalone = ("_collections_abc", "_weakrefset", "abc", "bisect", "codecs", "copyreg", "enum",
                  "functools", "genericpath", "io", "keyword", "operator", "os", "posixpath", "reprlib",
                  "stat", "struct", "types", "warnings", "weakref")
    sources = [stdlib / (name + ".py") for name in standalone]
    for package in ("collections", "encodings", "json", "re"):
        sources.extend(sorted((stdlib / package).glob("*.py")))
    return sources


def frozen_tools(build: Path, upstream: Path, cpython: Path) -> Path:
    if sys.version_info[:2] != (3, 12):
        raise RuntimeError("Use Python 3.12 to freeze modules for the console's CPython 3.12 runtime.")
    stage = build / "python"
    scripts = ROOT / "compiler"
    modules: dict[str, bytes] = {}
    for folder, filenames in {
        "a64": ("__init__", "codegen", "common", "jumptable", "module", "simd", "translate"),
        "shaders": ("nvshader", "sass", "glsl"),
    }.items():
        (stage / folder).mkdir(parents=True, exist_ok=True)
        for stem in filenames:
            relative = Path(folder) / (stem + ".py")
            source = stage / relative
            shutil.copyfile(upstream / relative, source)
            patch = scripts / (stem + ".py.patch")
            if patch.is_file():
                subprocess.run(["patch", "--batch", "--forward", str(source), "-i", str(patch)], check=True)
            modules[relative.as_posix() if folder == "a64" else source.name] = source.read_bytes()
    for name in ("sink", "lift", "brps64_shader", "brps64_overlay"):
        public = name if name.startswith("brps64_") else "brps64_" + name
        modules[public + ".py"] = (scripts / (name + ".py")).read_bytes()
    modules["brps64_render_profile.py"] = (ROOT / "builder/render_profile.py").read_bytes()
    modules["brps64_online_labels.py"] = (ROOT / "builder/online_labels.py").read_bytes()
    hooks = (ROOT / "games/spaceanimals/hooks.txt").read_text().splitlines()
    entries = tuple(tuple(line.split()) for line in hooks if line.strip() and not line.startswith("#"))
    modules["brps64_recipe.py"] = f"HOOKS = {entries!r}\n".encode()

    stdlib = cpython / "Lib"
    for source in stdlib_sources(cpython):
        modules[source.relative_to(stdlib).as_posix()] = source.read_bytes()

    output = build / "frozen.c"
    rows = []
    with output.open("w", encoding="ascii") as f:
        f.write("#include <Python.h>\n")
        for index, (filename, source_bytes) in enumerate(sorted(modules.items())):
            parts = filename.removesuffix(".py").split("/")
            package = parts[-1] == "__init__"
            name = ".".join(parts[:-1] if package else parts)
            code = compile(source_bytes, f"<frozen {name}>", "exec", dont_inherit=True, optimize=0)
            bytecode = marshal.dumps(code)
            label = f"module_{index}"
            f.write(f"static const unsigned char {label}[] = {{\n")
            for offset in range(0, len(bytecode), 32):
                f.write(",".join(map(str, bytecode[offset:offset + 32])) + ",\n")
            f.write("};\n")
            rows.append(f'    {{"{name}", {label}, sizeof({label}), {int(package)}, NULL}},\n')
        f.write("const struct _frozen brps64_frozen_modules[] = {\n")
        f.writelines(rows)
        f.write("    {NULL, NULL, 0, 0, NULL}\n};\n")
    return output


def embedded_files(build: Path, name: str, entries: list[tuple[str, Path]], symbol: str) -> tuple[Path, list[str], list[str]]:
    assembly = build / (name + ".S")
    declarations, table = [], []
    with assembly.open("w", encoding="utf-8") as f:
        f.write('.section .rodata,"a",@progbits\n')
        for index, (virtual, path) in enumerate(entries):
            ident = f"{symbol}_{index}"
            f.write(f".balign 16\n.globl {ident}\n.hidden {ident}\n{ident}:\n")
            f.write(f".incbin {json.dumps(str(path.resolve()), ensure_ascii=False)}\n")
            declarations.append(ident)
            table.append(f'    {{"{virtual}", {ident}, {path.stat().st_size}}},\n')
        f.write('.section .note.GNU-stack,"",@progbits\n')
    return assembly, declarations, table


def console_objects(clang: str, sdk: Path, build: Path, upstream: Path, flags: list[str],
                    guest_flags: list[str], abi_sources: tuple[str, ...], wraps: tuple[str, ...]) -> list[str]:
    build = build / "console-tools"
    build.mkdir(parents=True, exist_ok=True)
    src = ROOT / "compiler"
    support = ROOT / ".deps/console-sdk"
    libraries = json.loads((ROOT / "config/console-sdk.json").read_text())["libraries"]
    inputs = [support / "lib" / name for name in libraries]
    for path in [*inputs, support / "cpython/Include/Python.h", support / "include/pyconfig.h",
                 support / "include/glslang/Public/resource_limits_c.h"]:
        if not path.is_file():
            raise FileNotFoundError(f"Missing console compiler input {path}. See BUILD-ON-WSL.md.")

    cpython = support / "cpython"
    hacl = cpython / "Modules/_hacl"
    common = [f"-I{src}", f"-I{ROOT / 'runtime/setup'}", f"-I{build}", f"-I{support / 'include'}",
              f"-I{cpython / 'Include'}", f"-I{hacl}", f"-I{hacl / 'include'}"]
    c_options = [arg for arg in flags if arg != "-Werror"]
    cpp_options = [arg for arg in c_options if arg != "-std=c11"] + ["-std=c++17"]
    asm_options = ["-target", flags[flags.index("-target") + 1]]

    def compile_one(source: Path, options: list[str]) -> Path:
        obj = build / (source.name + ".o")
        subprocess.run([clang, *options, *common, "-c", str(source), "-o", str(obj)], check=True)
        return obj

    headers = []
    target = sdk / "kit/sdk/target/include"
    roots = {"glue": ROOT / "runtime/include", "runtime": upstream / "runtime",
             "libcpp": target / "c++/v1", "include": target}
    for virtual in (src / "headers.txt").read_text().splitlines():
        _, _, name, relative = virtual.split("/", 3)
        headers.append((virtual, roots[name] / relative))
    asm, names, table = embedded_files(build, "compiler-headers", headers, "brp_compiler_header")
    c = build / "compiler-headers.c"
    c.write_text('#include "compile.h"\n' + "".join(f"extern const char {n}[];\n" for n in names)
                 + "const CompileFile barrel_headers[] = {\n" + "".join(table) + "};\n"
                 + f"const int barrel_header_count = {len(headers)};\n")
    objects = [compile_one(asm, asm_options), compile_one(c, c_options)]

    guest_entries = [(f"/br/support{i}.o", compile_one(ROOT / rel, guest_flags))
                     for i, rel in enumerate(abi_sources)]
    guest_entries.append(("/br/builtins.a", sdk / "kit/lib/libclang_rt.builtins-x86_64.a"))
    asm, names, table = embedded_files(build, "guest-support", guest_entries, "barrel_guest_support")
    (build / "guest-support.h").write_text(
        "#pragma once\n#include <stddef.h>\n"
        "struct SupportObject { const char *path; const unsigned char *data; size_t length; };\n"
        + "".join(f'extern "C" const unsigned char {n}[];\n' for n in names)
        + "static const SupportObject support_objects[] = {\n" + "".join(table) + "};\n"
        + "static const char *const guest_wraps[] = {\n" + "".join(f'    "{w}",\n' for w in wraps) + "};\n")
    objects.append(compile_one(asm, asm_options))
    frozen = frozen_tools(build, upstream, cpython)
    # Cache entries must survive player/UI-only updates, never a change to
    # translation, instruction discovery, the bundled compiler or its headers.
    recipe = hashlib.sha256(b"BRPS64 CPU checkpoint v1\0")
    dependencies = [
        src / "lift.py", src / "sink.py", src / "cc-unit.cpp", src / "generate.c",
        src / "cc-port.c", ROOT / "runtime/setup/direct_target.h",
        ROOT / "games/spaceanimals/hooks.txt", ROOT / "config/console-sdk.json",
        *sorted((build / "python/a64").glob("*.py")),
    ]
    for file in dependencies:
        recipe.update(hashlib.sha256(file.read_bytes()).digest())
    for virtual, file in headers:
        recipe.update(virtual.encode() + b"\0" + hashlib.sha256(file.read_bytes()).digest())
    (build / "cpu-recipe.h").write_text(f'#define BRPS64_CPU_RECIPE "{recipe.hexdigest()}"\n')
    for source in (src / "generate.c", frozen, src / "cc-port.c", hacl / "Hacl_Hash_SHA1.c"):
        objects.append(compile_one(source, c_options))
    for source in (src / "cc-unit.cpp", src / "shader-bridge.cpp"):
        objects.append(compile_one(source, cpp_options))
    return [str(item) for item in [*objects, *inputs]]
