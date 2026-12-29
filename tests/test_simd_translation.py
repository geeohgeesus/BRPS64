"""Compare BRPS64's generated SIMD expressions with the original translator."""
import os
import platform
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path
from shutil import which
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
UPSTREAM = ROOT / ".deps/SpaceAnimalsRecomp/recomp"


def translators():
    # The disassembler and console writer are not used for single instructions.
    stubs = {name: types.ModuleType(name) for name in ("_brtools", "capstone")}
    with mock.patch.dict(sys.modules, stubs), mock.patch.object(
        sys, "path", [str(ROOT / "compiler"), str(UPSTREAM), *sys.path]
    ):
        import lift
        import sink
        return lift, sink


def instructions():
    # Independent opcodes for each instruction family, with and without Q.
    binary = [
        0x0e20d400, 0x0ea0d400, 0x2e20dc00, 0x2e20d400, 0x0e20cc00, 0x0ea0cc00,
        0x2e002000, 0x0e803800, 0x0e807800, 0x6e004000, 0x6e006000, 0x4e802800, 0x4e806800,
        0x0ea01c00, 0x0e201c00, 0x2e201c00, 0x2e601c00, 0x2ea01c00, 0x2ee01c00,
        0x2ea0e400, 0x2e20e400, 0x0e20e400,
    ]
    unary = [0x2ea0f800, 0x0ea0f800, 0x0ea00800, 0x0e040400, 0x0e0c0400, 0x0e140400, 0x0e1c0400]
    for base in (0x0f801000, 0x0f805000, 0x0f809000):
        for lane in range(4):
            binary.append(base | ((lane >> 1) << 11) | ((lane & 1) << 21))
    for q in (0, 1 << 30):
        for op in binary:
            if not q and op & (1 << 30):
                continue
            for a, b, d in ((1, 18, 2), (1, 2, 18), (1, 18, 1), (1, 18, 18), (2, 2, 2)):
                yield op | q | (b << 16) | (a << 5) | d
        for op in unary:
            for d in (1, 2):
                yield op | q | (1 << 5) | d


def generated_cases(lift, sink):
    engine = object.__new__(lift.ConsoleRecompiler)
    code = ['#include "cpu.h"', '#include <cstdio>', sink.VECTOR_ARITHMETIC]
    tests = []
    for j, word in enumerate(instructions()):
        ins = lift.translate(word, 0x1000)
        reference = ins.code
        engine.ps5_vector_arithmetic(ins)
        if ins.unimpl or reference == ins.code:
            raise AssertionError(f"Missing optimized translation for {word:08x}")
        for name, body in (("original", reference), ("fast", ins.code)):
            code.append(f"static __attribute__((noinline)) void {name}{j}(CPUState* ctx) {{ {body} }}")
        tests.append(f"{{original{j},fast{j},0x{word:x}u}}")
    return "\n".join(code) + "\n" + CHECK.replace("TEST_CASES", ",\n".join(tests))


CHECK = r"""
using Function = void (*)(CPUState *);
struct Entry { Function old, candidate; uint32_t word; };
static const Entry table[] = {TEST_CASES};
int main(){
  CPUState ctx{},other{};
  unsigned count=0,seed=0x6cbe067bu;
  const uint32_t special[]={0,0x80000000,1,0x80000001,0x007fffff,0x80800000,0x00800000,
    0x7f7fffff,0xff7fffff,0x7f800000,0xff800000,0x7f812345,0xff812345,
    0x7fc01234,0xffc54321,0x3f800000,0xbf800000,0x3eaaaaab,0x3f800001,0x3f7fffff};
  for(auto test:table)for(unsigned i=0;i<16384;i++){
    ctx.fpcr=(i&1u)<<25;
    for(unsigned reg=0;reg<3;reg++) for(unsigned lane=0;lane<4;lane++){
      seed ^= seed<<13; seed ^= seed>>17; seed ^= seed<<5;
      ctx.v[reg==2?18:reg+1].u32[lane] = (i&2) ? seed : special[seed%20];
    }
    other=ctx;
    test.old(&ctx);test.candidate(&other);
    if(memcmp(ctx.v,other.v,sizeof(ctx.v))!=0) {
      fprintf(stderr,"Mismatch %08x round %u\n",test.word,i);return 1;
    }
    count++;
  }
  printf("%u matching results\n",count);
}
"""


class VectorOps(unittest.TestCase):
    def test_writer(self):
        with mock.patch.dict(sys.modules, {"_brtools": mock.Mock()}), mock.patch.object(
            sys, "path", [str(ROOT / "compiler"), *sys.path]
        ):
            import sink
            for op in ("brps64_shuffle<", "brps64_arithmetic4<", "brps64_bits<", ""):
                with sink.Output("unit.cpp") as output:
                    output.write('#include "cpu.h"\n' + op)
                data = sink._brtools.write_unit.call_args.args[1].decode()
                self.assertEqual(data.count(sink.VECTOR_ARITHMETIC), int(bool(op)))

    @unittest.skipUnless((UPSTREAM / "a64").is_dir(), "Local CPU translator required")
    def test_other_encodings_unchanged(self):
        lift, _ = translators()
        engine = object.__new__(lift.ConsoleRecompiler)
        for word in (0x6e60dc20, 0x4e60d400, 0x6e60d400, 0x5f809000, 0x6f809004, 0x4ee0f820):
            ins = lift.translate(word, 0x1000)
            reference = ins.code
            engine.ps5_vector_arithmetic(ins)
            self.assertEqual(ins.code, reference, f"{word:08x}")

    def test_generated_vectors(self):
        cxx = os.environ.get("CXX") or which("clang++") or which("clang++-18")
        if (not cxx or not (UPSTREAM / "a64").exists() or
                platform.machine().lower() not in ("amd64", "x86_64")):
            self.skipTest("Local CPU translator and x86-64 Clang required")
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "test.cpp"
            source.write_text(generated_cases(*translators()))
            binary = source.with_suffix("")
            subprocess.run([
                cxx, "-std=c++17", "-march=native", "-O1", "-ffp-contract=off", "-fno-strict-aliasing",
                "-I", str(UPSTREAM / "runtime"), "-include", "clang_compat.h",
                str(source), "-o", str(binary)
            ], check=True)
            subprocess.run([str(binary)], check=True, timeout=30)


if __name__ == "__main__":
    unittest.main()
