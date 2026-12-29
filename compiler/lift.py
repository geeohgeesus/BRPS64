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
    # Only vector instructions are eligible. The 64-bit forms clear the upper half.
    vector_operators = {
        0x0e20d400: "+", 0x0ea0d400: "-", 0x2e20dc00: "*",
        0x0e20cc00: "a", 0x0ea0cc00: "s", 0x2e20d400: "p",
    }
    bit_operators = {
        0x0ea01c00: "|", 0x0e201c00: "&", 0x2e201c00: "^",  # ORR, AND, EOR
        0x2e601c00: "b", 0x2ea01c00: "i", 0x2ee01c00: "f",  # BSL, BIT, BIF
        0x2ea0e400: ">", 0x2e20e400: "g", 0x0e20e400: "=",  # FCMGT, FCMGE, FCMEQ
    }
    unary_operators = {0x2ea0f800: "-", 0x0ea0f800: "a"}  # FNEG, FABS
    indexed_operators = {0x0f809000: "*", 0x0f801000: "a", 0x0f805000: "s"}

    # Select lanes from left[0:4] followed by right[0:4]. All indices are
    # compile-time constants, so no per-byte extraction loop is needed.
    shuffles = {
        0x6e002000: (4, 1, 2, 3, 4),  # EXT #4
        0x6e004000: (4, 2, 3, 4, 5),  # EXT #8
        0x6e006000: (4, 3, 4, 5, 6),  # EXT #12
        0x2e002000: (2, 1, 4, 0, 0),  # EXT #4 on two lanes
        0x0e803800: (2, 0, 4, 0, 0),  # ZIP1
        0x0e807800: (2, 1, 5, 0, 0),  # ZIP2
        0x4e803800: (4, 0, 4, 1, 5),
        0x4e807800: (4, 2, 6, 3, 7),
        0x4e802800: (4, 0, 4, 2, 6),  # TRN1
        0x4e806800: (4, 1, 5, 3, 7),  # TRN2
    }

    unary_shuffles = {}
    for _size in (2, 4):
        _q = 0x40000000 if _size == 4 else 0
        unary_shuffles[0x0ea00800 | _q] = (_size, 1, 0, 3, 2)  # REV64
        for _element in range(4):
            unary_shuffles[0x0e040400 | _q | (_element << 19)] = (_size,) + (_element,) * 4  # DUP
    del _size, _q, _element

    def __init__(self, *args, **kwargs):
        self.instruction_templates = {}
        super().__init__(*args, **kwargs)

    def ps5_vector_arithmetic(self, decoded):
        word = decoded.word
        if (word & 0x9e000000) != 0x0e000000 or decoded.kind != SEQ or decoded.unimpl:
            return
        dst, left, right = word & 31, (word >> 5) & 31, (word >> 16) & 31
        lanes = 4 if word & 0x40000000 else 2
        perm = self.shuffles.get(word & 0xffe0fc00)
        unary = word & 0xbffffc00
        if perm is None:
            perm = self.unary_shuffles.get(word & 0xfffffc00)
            if perm is not None:
                right = left
        if perm is not None:
            args = ", ".join(map(str, perm))
            decoded.code = (f"ctx->v[{dst}] = brps64_shuffle<{args}>("
                            f"ctx->v[{left}], ctx->v[{right}]);")
            return
        mask = word & 0xbfe0fc00
        bit = self.bit_operators.get(mask)
        if bit is None and unary in self.unary_operators:
            bit = self.unary_operators[unary]
            right = left
        if bit is not None:
            acc = f", ctx->v[{dst}]" if bit in ("b", "i", "f") else ""
            decoded.code = (f"ctx->v[{dst}] = brps64_bits<'{bit}', {lanes}>("
                            f"ctx->v[{left}], ctx->v[{right}]{acc});")
            return
        operator = self.vector_operators.get(mask)
        idx = -1
        if operator is None:
            operator = self.indexed_operators.get(word & 0xbfc0f400)
            if operator is None:
                return
            idx = ((word >> 10) & 2) | ((word >> 21) & 1)
        acc = f", ctx->v[{dst}]" if operator in ("a", "s") else ""
        decoded.code = (f"ctx->v[{dst}] = brps64_arithmetic4<'{operator}', {lanes}, {idx}>("
                        f"ctx, ctx->v[{left}], ctx->v[{right}]{acc});")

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


# Main-module batch IDs in the v131072 first-install cache. Each range covers
# whole batches intersecting the 27 CPU groups profiled on the desktop.
# Updating a cache never renumbers a batch or replaces a registration table.
PHYSICS_BATCHES = (
    (7299, 7319), (7328, 7338), (7365, 7374), (7383, 7420),
    (7429, 7439), (7447, 7465), (7614, 7634), (7643, 7716),
    (7724, 7735), (7743, 7754), (7788, 7799), (7826, 7846), (7855, 7861),
)


def physics_batches(order, functions, name):
    if name != "main" or functions != 251466 or len(order) != 7905:
        raise ValueError("Unexpected CPU layout for the physics update")
    selected = {i for first, end in PHYSICS_BATCHES for i in range(first, end)}
    batches = [i for i in order if i in selected]
    if len(batches) != 256:
        raise ValueError("Incomplete physics batch selection")
    return batches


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
    # Size the same object files in address order. Interleave the longest jobs
    # with short ones so expensive functions at the end do not hold up the link.
    # Filenames and the final link order are independent of scheduling.
    jobs = []
    first = weight = largest = 0
    for index, address in enumerate(addresses):
        units = max(1, (compiler.funcs[address].end - address) // 4)
        weight += units
        largest = max(largest, units)
        if weight >= 6000 or index + 1 == len(addresses):
            jobs.append((first, index + 1, largest, weight))
            first, weight, largest = index + 1, 0, 0
    order = list(range(len(jobs)))
    if len(jobs) >= 24:
        heavy = sorted(order, key=lambda j: (jobs[j][2], jobs[j][3]), reverse=True)[:len(jobs) // 8]
        moved = set(heavy)
        rest = iter(j for j in order if j not in moved)
        order = [heavy[i // 8] if i % 8 == 0 and i // 8 < len(heavy) else next(rest) for i in order]

    files = []
    tables = 1 if len(addresses) <= 4096 else 1 + (len(addresses) + 2047) // 2048
    refreshing = name == "main" and output.endswith("/cpu-physics-v1")
    if refreshing:
        order = physics_batches(order, len(addresses), name)
        tables = 0
    for ordinal in order:
        first, end, _, _ = jobs[ordinal]
        batch = addresses[first:end]
        _brtools.progress("Building CPU objects", len(files), len(order) + tables)
        prefix = f"{name}_{ordinal:05d}"
        path = os.path.join(output, prefix + "_0000.cpp")
        if _brtools.reuse_unit(path):
            files.append(path)
        else:
            files.extend(compiler.write(output, batch, len(batch) + 1,
                                        prefix=prefix, dispatch=False))
        for member in batch:
            compiler.funcs[member].oublier()
        compiler.cache.clear()

    if len(compiler.funcs) != len(discovered):
        raise RuntimeError("Function discovery changed while emitting code")
    if refreshing:
        return files
    if len(addresses) <= 4096:
        path = os.path.join(output, name + "_dispatch.cpp")
        files.append(path if _brtools.reuse_unit(path) else compiler._write_dispatch(output, addresses, name))
    else:
        from brps64_sink import Output
        registrations = []
        for start in range(0, len(addresses), 2048):
            _brtools.progress("Building CPU objects", len(files), len(order) + tables)
            part = f"{name}_part_{start // 2048:04d}"
            path = os.path.join(output, part + "_dispatch.cpp")
            files.append(path if _brtools.reuse_unit(path) else
                         compiler._write_dispatch(output, addresses[start:start + 2048], part, auto_register=False))
            registrations.append(f"recomp_register_{part}")
        path = os.path.join(output, name + "_dispatch.cpp")
        if _brtools.reuse_unit(path):
            files.append(path)
            return files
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
