from pathlib import Path
import os
import subprocess
import tempfile
import unittest


class LanguageMenuTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        from builder.artwork import write_boot_image
        from builder.language_art import write_language_art

        artwork = tempfile.TemporaryDirectory()
        cls.addClassCleanup(artwork.cleanup)
        out = Path(artwork.name)
        root = Path(__file__).resolve().parents[1]
        cls.art_obj = out / "artwork.o"
        write_boot_image(out / "brps64-background.bgra")
        write_language_art(out / "brps64-language.bin")
        subprocess.run([os.environ.get("CC", "cc"), "-c", str(root / "runtime/graphics/boot_image.S"),
                        "-o", str(cls.art_obj)], cwd=out, check=True)

    def test_first_launch_and_saved_selection(self):
        self.run_fixture("test_language_menu.cpp")

    def test_boot_and_cached_settings_upgrade(self):
        self.run_fixture("test_language_setup.cpp")

    def run_fixture(self, source):
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as temp:
            obj = Path(temp) / "language.o"
            binary = Path(temp) / "language-test"
            opts = ["-Wall", "-Wextra", "-Werror", "-I", str(root / "runtime/include"),
                    "-I", str(root / "ps5host/include")]
            subprocess.run([os.environ.get("CC", "cc"), "-std=c11", *opts,
                            "-c", str(root / "runtime/src/game_language.c"), "-o", str(obj)], check=True)
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", *opts,
                            str(root / "tests" / source), str(obj), str(self.art_obj), "-o", str(binary)], check=True)
            subprocess.run([str(binary), temp], check=True)
