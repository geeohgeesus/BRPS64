import ctypes.util
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from builder.nup import build_nup
from builder.title import load_title


class ConsoleBackupTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shutil.which("cc") or shutil.which("clang")
        cxx = shutil.which("c++") or shutil.which("clang++")
        library = ctypes.util.find_library("zstd")
        if not cc or not cxx or not library or not shutil.which("zstd"):
            raise unittest.SkipTest("The setup tests need C, C++, and zstd")
        cls.work = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.work.cleanup)
        build = Path(cls.work.name)
        source = Path(__file__).resolve().parents[1] / "runtime" / "setup"
        obj = build / "sha.o"
        subprocess.run([cc, "-c", str(source / "sha256.c"), "-o", str(obj)], check=True)
        cls.probe = build / "probe"
        subprocess.run([cxx, "-std=c++17", "-I", str(source), str(Path(__file__).with_name("backup_probe.cpp")),
                        str(source / "backup.cpp"), str(source / "prepare.cpp"), str(obj),
                        "-l:" + library, "-o", str(cls.probe)], check=True)
        title = load_title()
        cls.title = int(title["game_title_id"], 16)
        cls.update = title["game_version"]

    def test_compile_jobs_preserve_order_and_handle_failure_and_cancellation(self):
        cxx = shutil.which("c++") or shutil.which("clang++")
        source = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as tmp:
            program = Path(tmp) / "compile-jobs"
            subprocess.run([cxx, "-std=c++17", "-pthread", "-I", str(source / "runtime/setup"),
                            str(source / "tests/test_compile_jobs.cpp"), "-o", str(program)], check=True)
            subprocess.run([str(program)], check=True, timeout=10)

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.nup = self.root / "backup.nup"

    def run_probe(self, mode):
        return subprocess.run([str(self.probe), mode, str(self.nup), str(self.root), str(self.title), str(self.update)],
                              text=True, capture_output=True)

    def make_backup(self):
        game = b"private-fixture-" * 90000
        code = b"NSO0" + bytes(range(256)) * 3072
        self.nup.write_bytes(build_nup([
            dict(title_id=self.title, version=0, kind=0,
                 files=[("exefs/main", b"base", False), ("romfs/data.zip", b"old", False),
                        ("romfs/settings", b"base option", True)]),
            dict(title_id=self.title, version=self.update, kind=1,
                 files=[("exefs/main", code, True), ("romfs/data.zip", game, False)]),
            dict(title_id=self.title + 1, version=self.update, kind=1, files=[("exefs/main", b"unrelated", False)]),
        ]))
        return code, game

    def test_prepares_merged_input_and_resumes_after_cancel(self):
        code, game = self.make_backup()
        self.assertEqual(self.run_probe("cancel").returncode, 1)
        output, = (self.root / "build-input").glob("*/game")
        self.assertEqual((output / "exefs/main").read_bytes(), code)
        self.assertFalse((output / "romfs/data.zip").exists())
        mtime = (output / "exefs/main").stat().st_mtime_ns
        result = self.run_probe("prepare")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual((output / "romfs/data.zip").read_bytes(), game)
        self.assertEqual((output / "romfs/settings").read_bytes(), b"base option")
        self.assertEqual((output / "exefs/main").stat().st_mtime_ns, mtime)

    def test_refuses_wrong_title_and_version(self):
        for title, version, expected in [(self.title+1, self.update, "different game"), (self.title, 0, "2.0.0")]:
            self.nup.write_bytes(build_nup([dict(title_id=title, version=version, kind=0,
                                                files=[("romfs/data.zip", b"game", False)])]))
            result = self.run_probe("inspect")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(expected, result.stdout)

    def test_verifies_and_reopens_game_assets_in_the_backup(self):
        code, game = self.make_backup()
        self.assertEqual(self.run_probe("cancel-partial").returncode, 1)
        partial, = (self.root / "build-input").glob("*/partial/*.part")
        result = self.run_probe("in-place")
        self.assertEqual(result.returncode, 0, result.stdout)
        output, = (self.root / "build-input").glob("*/game")
        self.assertFalse((output / "romfs/data.zip").exists())
        self.assertFalse(partial.exists())
        self.assertEqual((output / "exefs/main").read_bytes(), code)
        opened = self.run_probe("archive")
        self.assertEqual(opened.returncode, 0, opened.stdout)
        start, size = map(int, opened.stdout.split())
        self.assertEqual(self.nup.read_bytes()[start:start + size], game)
        original = (output / "archive.ref").read_bytes()
        (output / "archive.ref").write_bytes(original[:7] + b"0" * 64 + original[71:])
        self.assertNotEqual(self.run_probe("archive").returncode, 0)

    def test_compressed_archive_is_extracted_for_play(self):
        data = b"compressed game asset" * 44000
        self.nup.write_bytes(build_nup([dict(title_id=self.title, version=self.update, kind=0,
                                             files=[("exefs/main", b"program", False),
                                                    ("romfs/data.zip", data, True)])]))
        result = self.run_probe("in-place")
        self.assertEqual(result.returncode, 0, result.stdout)
        output, = (self.root / "build-input").glob("*/game")
        self.assertEqual((output / "romfs/data.zip").read_bytes(), data)
        self.assertFalse((output / "archive.ref").exists())

    def test_in_place_checks_the_entire_asset_before_saving_its_location(self):
        self.make_backup()
        data = bytearray(self.nup.read_bytes())
        data[data.index(b"private-fixture-private-fixture-") + 600000] ^= 1
        self.nup.write_bytes(data)
        result = self.run_probe("in-place")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("SHA-256", result.stdout)
        self.assertFalse(list((self.root / "build-input").glob("*/game/archive.ref")))

    def test_resumes_raw_file_and_repairs_a_changed_partial(self):
        _, game = self.make_backup()
        self.assertEqual(self.run_probe("cancel-partial").returncode, 1)
        partial, = (self.root / "build-input").glob("*/partial/*.part")
        prefix = partial.read_bytes()
        self.assertGreater(len(prefix), 0)
        self.assertLess(len(prefix), len(game))
        self.assertEqual(prefix, game[:len(prefix)])
        partial.write_bytes(prefix[:-1] + bytes([prefix[-1] ^ 1]))
        result = self.run_probe("prepare")
        self.assertEqual(result.returncode, 0, result.stdout)
        final, = (self.root / "build-input").glob("*/game/romfs/data.zip")
        self.assertEqual(final.read_bytes(), game)
        self.assertFalse(partial.exists())

    def test_detects_corrupt_index_and_payload_before_publish(self):
        self.make_backup()
        data = bytearray(self.nup.read_bytes())
        data[24] ^= 1
        self.nup.write_bytes(data)
        self.assertIn("checksum", self.run_probe("inspect").stdout)
        data[24] ^= 1
        at = data.index(b"private-fixture-private-fixture-")
        data[at] ^= 1
        self.nup.write_bytes(data)
        result = self.run_probe("prepare")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("SHA-256", result.stdout)
        self.assertFalse(list((self.root / "build-input").glob("*/game/romfs/data.zip")))
