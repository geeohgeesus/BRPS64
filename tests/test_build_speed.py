"""Fast build tests use synthetic data and the same compiler front end as the console."""
import ctypes
import hashlib
import io
import os
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace as NS
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[1]


class BuildSpeedTests(unittest.TestCase):
    def test_full_and_scalar_sha_match_reference(self):
        cc = shutil.which("cc") or shutil.which("clang")
        if not cc:
            self.skipTest("Needs C compiler")
        data = bytes(range(251)) * 8397
        with tempfile.TemporaryDirectory() as tmp:
            for mode in ("auto", "scalar"):
                path = Path(tmp) / (mode + ".so")
                extra = ["-DBRPS64_SCALAR_SHA"] if mode == "scalar" else []
                subprocess.run([cc, "-shared", "-fPIC", "-O2", *extra, str(ROOT / "runtime/setup/sha256.c"),
                                "-o", str(path)], check=True)
                lib = ctypes.CDLL(str(path))
                result = ctypes.create_string_buffer(32)
                for limit in (0, 1, 55, 56, 64, 4095, 4096, 4097, 4160, 1048576, len(data)):
                    lib.pl_sha256(data, ctypes.c_size_t(limit), result)
                    self.assertEqual(result.raw, hashlib.sha256(data[:limit]).digest())
                state = ctypes.create_string_buffer(256)
                lib.pl_sha256_init(state)
                start = 0
                for pos in (1, 4096, 8281, 37007, 2000000, len(data)):
                    lib.pl_sha256_update(state, data[start:pos], ctypes.c_size_t(pos - start))
                    start = pos
                lib.pl_sha256_final(state, result)
                self.assertEqual(result.raw, hashlib.sha256(data).digest())

    def test_unsupported_shader_records_id_stage_and_reason(self):
        logs = []
        class Unsupported(Exception):
            pass
        def translate(stage):
            raise Unsupported("unsupported fixture operation")
        tools = NS(have_shader=lambda key: False, unsupported_shader=lambda *args: logs.append(args))
        with patch.dict(sys.modules, _brtools=tools, glsl=NS(translate=translate, Unsupported=Unsupported),
                        nvshader=NS()):
            shader = runpy.run_path(str(ROOT / "compiler/brps64_shader.py"))
        item = NS(hash="0123456789abcdef",kind="frag")
        self.assertEqual(shader["compile_stage"](item), 0)
        self.assertEqual(logs,[(item.hash, item.kind, "unsupported fixture operation")])

    def test_header_scan_dense_sparse_and_bad_reads(self):
        calls = []
        payload = bytearray(1024 * 1024)
        def read(offset, length):
            calls.append((offset,length))
            return bytes(payload[offset:offset+length])
        tools = NS(read_archive=read)
        with patch.dict(sys.modules, _brtools=tools, glsl=NS(), nvshader=NS()):
            mod = runpy.run_path(str(ROOT / "compiler/brps64_shader.py"))
        new = mod["Archive"](len(payload))
        old = mod["Archive"](len(payload))
        positions = [4096+400*i for i in range(400)] + [300000,500000,900000]
        payload[:12] = struct.pack("<4sII", b"VZIP", len(positions), 0)
        # The index itself must end before the first valid asset.
        for i, pos in enumerate(positions):
            off = pos+20000
            mod["RECORD"].pack_into(payload,12+mod["RECORD"].size*i,0,0,off,300,300,0,0)
            if i % 7 == 0:
                payload[off:off+4] = mod["PACKAGE_MAGIC"]
        entries = new.entries()
        calls.clear()
        table_size = len(positions) * mod["RECORD"].size
        self.assertEqual(new.read(12,table_size), bytes(payload[12:12+table_size]))
        self.assertFalse(calls)
        expected = [old.starts_with_package(entry) for entry in entries]
        previous_bytes = sum(n for _,n in calls)
        calls.clear()
        actual = []
        for entry, head in new.scan_headers(entries):
            self.assertEqual(head, bytes(payload[entry[0]:entry[0]+48]))
            actual.append(new.starts_with_package(entry, head))
        self.assertEqual(expected, actual)
        self.assertLess(sum(n for _,n in calls), previous_bytes)
        self.assertEqual(calls[-1][1], 48)
        tools.read_archive = lambda offset, size: b""
        with self.assertRaises(OSError):
            list(new.scan_headers(entries))

    def test_resume_keeps_same_function_groups_and_dispatch(self):
        created, hits, planned = {}, set(), []
        class Sink(io.StringIO):
            def __init__(self,path):
                super().__init__()
                self.path = path
            def __exit__(self,*args):
                created[self.path] = self.getvalue()
                return super().__exit__(*args)
        tools = NS(progress=lambda label, done, total: planned.append(total) if label == "Building CPU objects" else None,
                   direct_targets=lambda *args: (), reuse_unit=lambda path: path in hits)
        with patch.dict(sys.modules, {"_brtools":tools, "a64":NS(), "a64.codegen":NS(Recompiler=object),
                                     "a64.common":NS(Insn=None, SEQ=None), "a64.module":NS(Module=None),
                                     "a64.translate":NS(translate=None), "brps64_sink":NS(Output=Sink)}):
            mod = runpy.run_path(str(ROOT / "compiler/lift.py"))
            for count in (42, 5000):
                def write(out, batch, per_file, prefix, dispatch):
                    self.assertFalse(dispatch)
                    path = os.path.join(out, prefix + "_0000.cpp")
                    created[path] = tuple(batch)
                    return [path]
                def register(out, batch, prefix, auto_register=True):
                    path = os.path.join(out, prefix + "_dispatch.cpp")
                    created[path] = tuple(batch)
                    return path
                funcs = {i*400: NS(end=i*400+(30000 if i==count-1 else 400), oublier=lambda: None)
                         for i in range(count)}
                compiler = NS(funcs=funcs, base=0, m=NS(img=None), text_end=count*400+30000,
                              cache={}, write=write, _write_dispatch=register)
                created.clear()
                hits.clear()
                planned.clear()
                first = mod["emit_batches"](compiler,"/test","main")
                self.assertEqual(set(first), set(created))
                self.assertEqual(set(planned), {len(first)})
                bodies = [created[p] for p in sorted(first) if p.endswith("_0000.cpp")]
                self.assertEqual([a for batch in bodies for a in batch], sorted(funcs))
                if len(first) > 24:
                    self.assertIn(max(funcs), created[first[0]])
                saved = created.copy()
                hits.update(first[:-1])
                created.clear()
                self.assertEqual(first,mod["emit_batches"](compiler,"/test","main"))
                self.assertEqual(created,{first[-1]:saved[first[-1]]})
                hits.update(first)
                created.clear()
                self.assertEqual(first,mod["emit_batches"](compiler,"/test","main"))
                self.assertFalse(created)
