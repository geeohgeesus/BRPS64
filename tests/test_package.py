from __future__ import annotations

import json
import re
import tempfile
import unittest
from pathlib import Path

from builder.artwork import bc7_solid, dds_header, write_icon, write_solid_dds
from builder.package import assemble, render_param
from builder.ps5_link import EBOOT_TEXT_LIMIT, SOURCES, elf_exec_bytes
from builder.title import ROOT, load_title
from builder.upstream import preparer_steps, publish_shaders, write_cxx_wrapper


class PackageTests(unittest.TestCase):
    def test_shell_ignores_previous_game_outputs(self):
        from unittest.mock import patch
        from builder.pipeline import build_product
        title = load_title()
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            data = out / title["data_dir_name"]
            disk = data / "game/romfs"
            disk.mkdir(parents=True)
            (disk / "data.zip").write_bytes(b"previous game data")
            (disk / "veclipse_build.cvar").write_bytes(b"invalid previous config")
            (out / "guest").mkdir()
            (out / "guest/old.o").write_bytes(b"previous guest")
            (out / "build").mkdir()
            (out / "build/guest.elf").write_bytes(b"previous executable")
            eboot = out / "build/eboot.bin"
            eboot.write_bytes(b"game-free test player")
            kit = out / "sdk/kit/title"
            (kit / "sce_sys").mkdir(parents=True)
            (kit / "sce_module").mkdir()
            (kit / "sce_sys/param.json").write_text("{}")
            (kit / "sce_module/libc.prx").write_bytes(b"test library")
            with (
                patch("builder.pipeline.ensure_sdk", return_value=out / "sdk"),
                patch("builder.pipeline.link_runtime", return_value=eboot) as link,
                patch("builder.package.write_home_backgrounds"),
                patch("builder.package.write_icon"),
            ):
                result, _, status = build_product(
                    nup=None, out=out, sdk=None, download_sdk=False, radv=True,
                    lift=False, shaders=False, jobs=1, storage="/data",
                )
            self.assertEqual(status, 0)
            self.assertFalse(link.call_args.kwargs["include_guest"])
            self.assertEqual((result / "eboot.bin").read_bytes(), b"game-free test player")
            self.assertFalse((data / "guest.elf").exists())
            self.assertFalse((data / "game/romfs_override").exists())
            self.assertEqual((disk / "data.zip").read_bytes(), b"previous game data")

    def test_engine_settings_are_published_as_a_separate_file(self):
        from builder.package import publish_render_settings
        with tempfile.TemporaryDirectory() as tmp:
            data = Path(tmp)
            original = data / "game/romfs/veclipse_build.cvar"
            original.parent.mkdir(parents=True)
            contents = '{"other.setting": 17, "out.desired_frame_time": 0.008, "render.ndsr_allowed": true}'
            original.write_text(contents)
            publish_render_settings(data)
            generated = data / "game/romfs_override/veclipse_build.cvar"
            settings = json.loads(generated.read_text())
            self.assertEqual(original.read_text(), contents)
            self.assertEqual((settings["other.setting"], settings["out.desired_frame_time"]), (17, 0.008))
            self.assertFalse(settings["render.ndsr_allowed"])
            self.assertFalse(settings["render.dlss_allowed"])
            self.assertEqual(settings["render.resolution_scale_console"], 1.0)
            before = generated.stat().st_mtime_ns
            publish_render_settings(data)
            self.assertEqual(before, generated.stat().st_mtime_ns)

    def test_console_and_package_render_settings_match(self):
        from builder.package import publish_render_settings
        from builder.render_profile import ps5_render_settings

        raw = b'\xef\xbb\xbf{"system.is_shipping_build":true}'
        expected = ps5_render_settings(raw)
        settings = json.loads(expected)
        self.assertTrue(settings["system.is_shipping_build"])
        self.assertEqual(settings["render.resolution_scale"], 1.0)
        self.assertFalse(settings["render.dynres_enabled"])
        self.assertEqual(expected, ps5_render_settings(expected))
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp) / "game"
            source = game / "romfs" / "veclipse_build.cvar"
            source.parent.mkdir(parents=True)
            source.write_bytes(raw)
            publish_render_settings(Path(tmp))
            self.assertEqual((game / "romfs_override" / source.name).read_bytes(), expected)
            self.assertEqual(source.read_bytes(), raw)

    def test_shaders_publish_with_matching_binding_metadata(self):
        with tempfile.TemporaryDirectory() as tmp:
            tree = Path(tmp) / "upstream"
            src = tree / "recomp/build/full/shader_cache"
            target = Path(tmp) / "shader-cache"
            src.mkdir(parents=True)
            (src / "1234.spv").write_bytes(b"shader")
            with self.assertRaisesRegex(FileNotFoundError, "1234"):
                publish_shaders(tree, target)
            self.assertFalse(target.exists())
            (src / "1234.meta").write_text("banks 0 1")
            (src / "1234.comp.glsl").write_text("source")
            self.assertEqual(publish_shaders(tree, target), 1)
            self.assertEqual(sorted(p.name for p in target.iterdir()), ["1234.meta", "1234.spv"])
            self.assertEqual((target / "1234.meta").read_text(), "banks 0 1")

    def test_artwork_and_param(self) -> None:
        for rgb in [(0, 0, 0), (12, 28, 58)]:
            block = bc7_solid(*rgb)
            self.assertEqual(len(block), 16)
            bits = int.from_bytes(block, "little")
            self.assertEqual(bits & 255, 1 << 5)
            for endpoint in (0, 1):
                colors = [(bits >> (8 + 14 * c + 7 * endpoint)) & 127 for c in range(3)]
                self.assertEqual(tuple((v << 1) | (v >> 6) for v in colors), rgb)
                self.assertEqual((bits >> (50 + 8 * endpoint)) & 255, 255)
        header = dds_header(8, 8)
        self.assertTrue(header.startswith(b"DDS "))
        self.assertEqual(len(header), 148)
        title = load_title()
        param = render_param({"attribute3": 1, "kernel": {}, "contentVersion": "01.000.000"}, title)
        self.assertEqual(param["contentVersion"], "01.001.000")
        self.assertEqual(param["titleId"], "PPSA96464")
        self.assertEqual(param["conceptId"], "96464")
        self.assertEqual(param["contentId"], "UP9000-PPSA96464_00-PS5SARRECOMP0001")
        self.assertEqual(param["attribute3"], 0x140040)
        self.assertEqual(param["kernel"]["flexibleMemorySize"], 754974720)
        self.assertEqual(len(param["contentId"]), 36)
        self.assertNotIn("LONGSHOT", json.dumps(param))
        with tempfile.TemporaryDirectory() as tmp:
            icon = Path(tmp) / "icon0.png"
            write_icon(icon, 32)
            self.assertTrue(icon.read_bytes().startswith(b"\x89PNG"))
            dds = Path(tmp) / "pic0.dds"
            write_solid_dds(dds, 8, 8, (12, 28, 58))
            self.assertEqual(dds.stat().st_size, 148 + 4 * 16)

    def test_assemble_layout(self) -> None:
        title = load_title()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            eboot = root / "eboot.bin"
            libc = root / "libc.prx"
            symbols = root / "symbols.txt"
            eboot.write_bytes(b"EBOOT")
            libc.write_bytes(b"LIBC")
            symbols.write_text("1000 host_boot\n", encoding="utf-8")
            title_dir = root / "title"
            data_dir = root / "data"
            (data_dir / "game" / "exefs").mkdir(parents=True)
            (data_dir / "game" / "exefs" / "main").write_bytes(b"kept")
            assemble(
                title,
                title_dir,
                data_dir,
                eboot,
                libc,
                {"attribute3": 5},
                symbols,
                cover=(8, 8),
            )
            self.assertEqual((title_dir / "eboot.bin").read_bytes(), b"EBOOT")
            self.assertEqual((title_dir / "sce_module" / "libc.prx").read_bytes(), b"LIBC")
            self.assertEqual((title_dir / "sar_data_root.txt").read_text().strip(), "/data/BRPS64")
            self.assertTrue((title_dir / "sce_sys" / "icon0.png").read_bytes().startswith(b"\x89PNG"))
            first = (title_dir / "sce_sys" / "pic0.dds").read_bytes()
            self.assertTrue(first.startswith(b"DDS "))
            self.assertEqual(first, (title_dir / "sce_sys" / "pic1.dds").read_bytes())
            self.assertGreater(len(set(first[i:i + 16] for i in range(148, len(first), 16))), 1)
            param = json.loads((title_dir / "sce_sys" / "param.json").read_text())
            self.assertEqual(param["localizedParameters"]["en-US"]["titleName"], "BRPS64")
            legal = title_dir / "legal"
            for target in re.findall(r"\]\(([^)#]+)\)", (legal / "NOTICE.md").read_text(encoding="utf-8")):
                if "://" not in target:
                    self.assertTrue((legal / target).is_file(), target)
            self.assertEqual((data_dir / "game" / "exefs" / "main").read_bytes(), b"kept")
            self.assertIn("debug=1", (data_dir / "sar.ini").read_text())
            self.assertTrue((data_dir / "logs").is_dir())
            self.assertTrue((data_dir / "save").is_dir())

    def test_wrapper_strips_host_target(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            sdk = Path(tmp)
            (sdk / "kit").mkdir()
            (sdk / "kit" / "kit.json").write_text(
                json.dumps({"target_flags": ["-target", "x86_64-sie-ps5", "-isysroot", "{kit}/sdk"]}),
                encoding="utf-8",
            )
            clang = sdk / "clang"
            clang.write_text("#!/bin/sh\necho \"$@\"\n", encoding="utf-8")
            clang.chmod(0o755)
            wrapper = write_cxx_wrapper(Path(tmp) / "ps5-cxx", clang, sdk)
            out = subprocess_check(
                wrapper, ["--target=x86_64-linux-gnu", "-march=x86-64-v3", "-c", "x.c"]
            )
        self.assertIn("-target x86_64-sie-ps5", out)
        self.assertIn("-DRECOMP_MEM_OFFSET=guest_host_delta", out)
        self.assertIn("-march=znver2", out)
        self.assertNotIn("linux-gnu", out)
        self.assertNotIn("x86-64-v3", out)
        self.assertTrue(all((ROOT / rel).is_file() for rel in SOURCES))

    def test_exec_bytes_and_limit(self) -> None:
        self.assertEqual(EBOOT_TEXT_LIMIT, 256 * 1024 * 1024)
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "tiny.elf"
            elf = bytearray(128)
            elf[0:4] = b"\x7fELF"
            elf[4] = 2
            elf[5] = 1
            elf[32:40] = (64).to_bytes(8, "little")
            elf[54:56] = (56).to_bytes(2, "little")
            elf[56:58] = (1).to_bytes(2, "little")
            ph = bytearray(56)
            ph[0:4] = (1).to_bytes(4, "little")
            ph[4:8] = (5).to_bytes(4, "little")
            ph[40:48] = (300).to_bytes(8, "little")
            path.write_bytes(bytes(elf[:64]) + bytes(ph))
            self.assertEqual(elf_exec_bytes(path), 300)

    def test_pins_match_the_title(self) -> None:
        pins = json.loads((ROOT / "config" / "pins.json").read_text(encoding="utf-8"))
        title = load_title()
        self.assertEqual(pins["spaceanimalsrecomp"]["commit"], title["upstream_commit"])
        self.assertEqual(pins["spaceanimalsrecomp"]["repo"], title["upstream_repo"])
        self.assertEqual(pins["ps5_kit"]["sha256"], title["sdk_sha256"])
        self.assertEqual(pins["ps5_kit"]["url"], title["sdk_url"])
        self.assertEqual(len(pins["glslang"]["sha256"]), 64)
        self.assertEqual(
            preparer_steps(True, True),
            ["verifier", "extraire", "images", "recompiler", "shaders"],
        )

    def test_repo_has_no_game_dump(self) -> None:
        banned_names = {"prod.keys", "title.keys", "keys.txt"}
        for path in ROOT.rglob("*"):
            if not path.is_file():
                continue
            if any(part in {".git", ".deps", "out", "build", "__pycache__"} for part in path.parts):
                continue
            self.assertNotIn(path.name, banned_names)
            self.assertFalse(path.suffix.lower() in {".nup", ".xci", ".nsp", ".nso", ".nca"})
            if path.stat().st_size >= 4 and path.suffix.lower() in {".bin", ".nso"}:
                self.fail(path)


def subprocess_check(wrapper: Path, args: list[str]) -> str:
    import subprocess

    result = subprocess.run(["python3", str(wrapper), *args], capture_output=True, text=True, check=True)
    return result.stdout
