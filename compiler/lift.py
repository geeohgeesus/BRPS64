"""Translate a verified module using the console's trusted copy of the upstream CPU generator."""
import io
import os
import struct

import _brtools
from a64.codegen import Recompiler
from a64.module import Module
from a64.common import Insn, SEQ
from a64.translate import translate


class ConsoleRecompiler(Recompiler):
    # All non-register bits of the four-lane single-precision forms.
    vector_operators = {0x4e20d400: "+", 0x4ea0d400: "-", 0x6e20dc00: "*"}

    def __init__(self, *args, **kwargs):
        self.instruction_templates = {}
        super().__init__(*args, **kwargs)

    def ps5_vector_arithmetic(self, decoded):
        word = decoded.word
        operator = self.vector_operators.get(word & 0xffe0fc00)
        if operator is None:
            return
        dst, left, right = word & 31, (word >> 5) & 31, (word >> 16) & 31
        decoded.code = (f"ctx->v[{dst}] = brps64_arithmetic4<'{operator}'>("
                        f"ctx, ctx->v[{left}], ctx->v[{right}]);")

    def insn(self, pc):
        decoded = self.cache.get(pc)
        if decoded is not None:
            return decoded
        word = self.m.word(pc - self.base)
        template = self.instruction_templates.get(word)
        if template is not None:
            decoded = Insn(pc, word, SEQ, template.code, template.target,
                           template.cond, template.reg, template.op)
            decoded.mem_base = template.mem_base
            decoded.mem_index = template.mem_index
            decoded.fp = template.fp
        else:
            decoded = translate(word, pc)
            self.ps5_vector_arithmetic(decoded)
            # ADR/ADRP, literal loads, branches and system instructions use their guest address.
            if (decoded.kind == SEQ and not decoded.unimpl and
                    (word >> 25) & 15 not in (10, 11) and
                    (word & 0x1f000000) != 0x10000000 and
                    (word & 0x3b000000) != 0x18000000):
                if len(self.instruction_templates) >= 65536:
                    self.instruction_templates.clear()
                self.instruction_templates[word] = decoded
        self.cache[pc] = decoded
        return decoded


MODULE_NAMES = ("rtld", "main", "subsdk0", "subsdk1", "subsdk2", "subsdk3", "sdk")
MAX_MODULE_BYTES = 512 << 20


def image_from_nso(nso):
    if len(nso) < 256 or nso[:4] != b"NSO0":
        raise ValueError("Missing NSO header")
    flags, = struct.unpack_from("<I", nso, 12)
    sections = []
    end = 0
    for index in range(3):
        offset, address, size, extra = struct.unpack_from("<4I", nso, 16 + 16 * index)
        packed, = struct.unpack_from("<I", nso, 96 + 4 * index)
        compressed = bool(flags & (1 << index))
        stored = packed if compressed else size
        if address < end or address + size > MAX_MODULE_BYTES or stored > MAX_MODULE_BYTES:
            raise ValueError("Invalid NSO memory range")
        if stored and (offset < 256 or offset + stored > len(nso)):
            raise ValueError("Invalid NSO file range")
        sections.append((offset, stored, address, size, compressed))
        end = address + size
    if end + extra < 8 or end + extra > MAX_MODULE_BYTES:
        raise ValueError("Invalid NSO image length")
    image = bytearray(end + extra)
    for index, (offset, stored, address, size, compressed) in enumerate(sections):
        data = nso[offset:offset + stored]
        if compressed and size:
            data = _brtools.lz4(data, size)
        if len(data) != size:
            raise ValueError("NSO segment length mismatch")
        start = 160 + index * 32
        if flags & (1 << (index + 3)) and _brtools.sha256(data) != nso[start:start + 32]:
            raise ValueError("NSO segment hash mismatch")
        image[address:address + size] = data
        del data
    return image, sections


def lift(module_path, name, output):
    import brps64_recipe
    if name not in MODULE_NAMES:
        raise ValueError("Unknown module")
    image, sections = image_from_nso(_brtools.read_module(module_path))
    model = Module(name, image, text_size=sections[0][3], ro_off=sections[1][2], data_off=sections[2][2])
    hooks = set()
    for module, symbol in brps64_recipe.HOOKS:
        if module == name:
            offset = int(symbol, 16) if symbol.startswith("0x") else model.exports[symbol]
            hooks.add(model.base + offset)
    compiler = ConsoleRecompiler(model, comments=False, trace=False, hooked=hooks, log=lambda *args: None)
    if name == "rtld":
        files = compiler.write_stream(output, per_file=128, prefix=name, log=lambda *args: None)
    else:
        files = emit_batches(compiler, output, name)
    return len(compiler.funcs), len(files)

def emit_batches(compiler, output, name):
    """Discover every callable entry before emitting direct calls in bounded batches."""
    pending = sorted(compiler.funcs)
    discovered = set(pending)
    while pending:
        for index, address in enumerate(pending):
            if index % 512 == 0:
                _brtools.progress("Finding functions", index, len(pending))
            function = compiler.funcs[address]
            targets = _brtools.direct_targets(compiler.m.img, address - compiler.base,
                                              function.end - compiler.base, compiler.text_end - compiler.base)
            for encoded in targets:
                target = compiler.base + (encoded & 0x7fffffff)
                if target not in compiler.funcs:
                    compiler.ensure_function(target, "bl" if encoded >> 31 else "b")
            if len(compiler.cache) > 50000:
                compiler.cache.clear()
        compiler.cache.clear()
        pending = sorted(compiler.funcs.keys() - discovered)
        discovered.update(pending)

    addresses = sorted(discovered)
    files = []
    batch = []
    weight = 0
    for index, address in enumerate(addresses):
        function = compiler.funcs[address]
        batch.append(address)
        weight += max(1, (function.end - address) // 4)
        if weight < 6000 and index + 1 < len(addresses):
            continue
        _brtools.progress("Translating functions", index + 1, len(addresses))
        files.extend(compiler.write(output, batch, len(batch) + 1,
                                    prefix=f"{name}_{len(files):05d}", dispatch=False))
        for member in batch:
            compiler.funcs[member].oublier()
        compiler.cache.clear()
        batch = []
        weight = 0

    if len(compiler.funcs) != len(discovered):
        raise RuntimeError("Function discovery changed while emitting code")
    if len(addresses) <= 4096:
        files.append(compiler._write_dispatch(output, addresses, name))
    else:
        from brps64_sink import Output
        registrations = []
        for start in range(0, len(addresses), 2048):
            _brtools.progress("Writing dispatch tables", start, len(addresses))
            part = f"{name}_part_{start // 2048:04d}"
            files.append(compiler._write_dispatch(output, addresses[start:start + 2048], part, auto_register=False))
            registrations.append(f"recomp_register_{part}")
        path = os.path.join(output, name + "_dispatch.cpp")
        with Output(path) as out:
            for function in registrations:
                out.write(f"void {function}();\n")
            out.write(f"void recomp_register_{name}() {{\n")
            for function in registrations:
                out.write(f"    {function}();\n")
            out.write("}\n")
            out.write(f"static int s_registered = (recomp_register_{name}(), 0);\n")
        files.append(path)
    return files
