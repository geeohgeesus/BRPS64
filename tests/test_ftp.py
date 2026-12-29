from __future__ import annotations

import json
import tempfile
import unittest
from pathlib import Path

from builder.ftp_deploy import FtpForbidden, SafeFTP, deploy, iter_uploads
from builder.title import console_data_root, console_title_root, load_title
from tests.fake_ftp import FakeFtp


class FtpTests(unittest.TestCase):
    def test_kill_is_refused_before_any_socket(self) -> None:
        ftp = SafeFTP()
        with self.assertRaises(FtpForbidden):
            ftp.putcmd("KILL")
        with self.assertRaises(FtpForbidden):
            ftp.putcmd("kill now")

    def test_deploy_uses_cwd_mlsd_and_skips_saves(self) -> None:
        title = load_title()
        metadata = json.dumps({"titleId": title["title_id"]}).encode("utf-8")
        install_root = f"/data/homebrew/{title['title_id']}"
        server = FakeFtp()
        self.addCleanup(server.close)
        server.files["/data/BRPS64/saves/keep.dat"] = b"save-me"
        server.files["/data/BRPS64/save/save_game_data.save"] = b"campaign"
        server.dirs.update({"/", "/data", "/data/BRPS64", "/data/BRPS64/saves", "/data/BRPS64/save"})
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            title_dir = root / title["title_id"]
            data_dir = root / title["data_dir_name"]
            (title_dir / "sce_module").mkdir(parents=True)
            (title_dir / "sce_sys").mkdir(parents=True)
            (title_dir / "eboot.bin").write_bytes(b"EBOOT")
            (title_dir / "sce_module" / "libc.prx").write_bytes(b"LIBC")
            (title_dir / "sce_sys" / "param.json").write_bytes(metadata)
            (title_dir / "sce_sys" / "icon0.png").write_bytes(b"PNG")
            (title_dir / title["marker_name"]).write_text("/data/BRPS64\n")
            (data_dir / "save").mkdir(parents=True)
            (data_dir / "save" / "save_game_data.save").write_bytes(b"never replace")
            (data_dir / "saves").mkdir(parents=True)
            (data_dir / "saves" / "local.dat").write_bytes(b"do-not-upload")
            (data_dir / "game" / "exefs").mkdir(parents=True)
            (data_dir / "game" / "exefs" / "main").write_bytes(b"NSO")
            (data_dir / title["ini_name"]).write_text("debug=1\n")
            big = data_dir / "game" / "romfs"
            big.mkdir(parents=True)
            (big / "blob.bin").write_bytes(b"12345")
            plan = iter_uploads(
                title_dir,
                data_dir,
                console_title_root(title),
                console_data_root(title),
            )
            self.assertTrue(plan[-1][0].name == "param.json")
            self.assertFalse(any("saves" in remote for _local, remote in plan))
            done = deploy(
                "127.0.0.1",
                server.port,
                title_dir,
                data_dir,
                console_title_root(title),
                console_data_root(title),
                stage_at=4,
            )
        self.assertIn("CWD", server.verbs)
        self.assertIn("MLSD", server.verbs)
        self.assertNotIn("KILL", server.verbs)
        self.assertEqual(server.files[f"{install_root}/eboot.bin"], b"EBOOT")
        self.assertEqual(server.files[f"{install_root}/sce_sys/param.json"], metadata)
        self.assertEqual(server.files["/data/BRPS64/game/exefs/main"], b"NSO")
        self.assertEqual(server.files["/data/BRPS64/saves/keep.dat"], b"save-me")
        self.assertNotIn("/data/BRPS64/saves/local.dat", server.files)
        self.assertEqual(server.files["/data/BRPS64/save/save_game_data.save"], b"campaign")
        self.assertEqual(server.files[f"{install_root}/sar_data_root.txt"], b"/data/BRPS64\n")
        stor_targets = [remote for how, remote in done if how == "stor"]
        self.assertTrue(stor_targets[-1].endswith("param.json"))
        self.assertTrue(any(remote.endswith("blob.bin") for remote in stor_targets))
