"""Run the actual host startup against isolated data folders."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

from builder.title import ROOT, console_data_root, load_title


class StorageTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.work.cleanup)
        cls.exe = Path(cls.work.name) / "paths"
        main = r"""
#include <stdio.h>
#include "ps5host_internal.h"
int main(void) {
    host_paths_init();
    puts(host_data_root());
    puts(host_build_root());
    return 0;
}
"""
        subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-DHOST_BUILD",
                        "-Ips5host/include", "ps5host/src/paths.c", "ps5host/src/ini.c",
                        "-x", "c", "-", "-o", str(cls.exe)], cwd=ROOT, text=True,
                       input=main, check=True)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.parent = Path(tmp.name)
        self.old = self.parent / "sar-ps5"
        self.new = self.parent / "BRPS64"
        self.save = Path("save/save_game_data.save")

    def start(self, folder):
        result = subprocess.check_output([self.exe], text=True,
                    env={**os.environ, "SAR_PS5_DATA":str(folder)})
        return tuple(map(Path, result.splitlines()))

    def put(self, folder, path, data):
        file = folder / path
        file.parent.mkdir(exist_ok=True, parents=True)
        file.write_bytes(data)
        return file.stat().st_ino

    def test_install(self):
        for device in ("/data", "/mnt/ext0", "/mnt/usb0"):
            self.assertEqual(console_data_root(load_title(), device), device + "/BRPS64")
        self.assertEqual(self.start(self.old), (self.new, self.new))
        self.assertFalse(self.old.exists())
        for name in ["save", "logs", "game", "shader-cache"]:
            self.assertTrue((self.new / name).is_dir())
        self.assertFalse((self.new / "saves").exists())

    def test_existing_build_and_save_move_together(self):
        key = "a"*64
        build = Path("build-input") / key
        contents = {
            self.save: b"progress", Path("language.ini"):b"jp", Path("sar.ini"):b"debug=0\n",
            Path("logs/boot.log"):b"log", Path("current-build"):(key+"\n").encode(),
            Path("shader-cache/test"):b"cache", Path("sdcard/a"):b"file",
            build/"guest.elf":b"\x7fELF\x02\x01"+bytes(10)+b"\x03\x00\x3e\x00",
            build/"partial/job":b"partial",
        }
        inodes = {name:self.put(self.old,name,data) for name,data in contents.items()}
        for folder in (self.new, self.old, self.new):
            self.assertEqual(self.start(folder), (self.new,self.new/build))
            self.assertFalse(self.old.exists())
            for name,data in contents.items():
                self.assertEqual((self.new/name).read_bytes(), data)
                self.assertEqual((self.new/name).stat().st_ino, inodes[name])

    def test_two_saves_never_overwrite(self):
        self.put(self.old,self.save,b"old")
        self.put(self.new,self.save,b"new")
        self.assertEqual(self.start(self.old), (self.new,self.new))
        self.assertEqual((self.old/self.save).read_bytes(), b"old")
        self.assertEqual((self.new/self.save).read_bytes(), b"new")

    def test_other_folder_cannot_hide_campaign(self):
        self.put(self.old,self.save,b"old")
        self.put(self.new,"logs/note",b"note")
        self.assertEqual(self.start(self.new), (self.old,self.old))
        self.assertEqual((self.new/"logs/note").read_bytes(), b"note")
        self.assertEqual((self.old/self.save).read_bytes(), b"old")

    def test_custom_folder_unchanged(self):
        folder = self.parent / "custom"
        self.put(self.old,self.save,b"old")
        self.assertEqual(self.start(folder), (folder,folder))
        self.assertTrue((self.old/self.save).is_file())
        self.assertFalse(self.new.exists())

    def test_unrelated_folder_unchanged(self):
        self.put(self.old, "unrelated", b"user")
        self.assertEqual(self.start(self.new), (self.new,self.new))
        self.assertEqual((self.old/"unrelated").read_bytes(), b"user")
