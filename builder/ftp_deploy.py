"""FTP deploy for ftpsrv (port 2121, anonymous).

Directory listings are CWD followed by MLSD. The KILL command is refused
before it can be written to the socket.
"""

from __future__ import annotations

import ftplib
import posixpath
from pathlib import Path

STORAGE_ROOTS = ("/data", "/mnt/ext0", "/mnt/ext1", "/mnt/usb0")
ALWAYS_UPLOAD = frozenset(
    {
        "eboot.bin",
        "libc.prx",
        "param.json",
        "icon0.png",
        "pic0.dds",
        "pic1.dds",
        "sar.ini",
        "sar_data_root.txt",
        "symbols.txt",
    }
)
SKIP_DIRS = frozenset({"saves", "logs"})


class FtpForbidden(RuntimeError):
    pass


class SafeFTP(ftplib.FTP):
    def putcmd(self, line: str) -> None:
        verb = line.strip().split(" ", 1)[0].upper()
        if verb == "KILL":
            raise FtpForbidden("FTP KILL is refused; it can kill the console")
        super().putcmd(line)

    def list_here(self) -> dict[str, int | None]:
        """MLSD the current directory. None means a subdirectory."""
        found: dict[str, int | None] = {}
        for name, facts in self.mlsd():
            if name in (".", ".."):
                continue
            if facts.get("type") == "dir":
                found[name] = None
            else:
                size = facts.get("size")
                found[name] = int(size) if size not in (None, "") else -1
        return found


def normalize_storage(storage: str) -> str:
    root = "/" + (storage or "/data").strip().strip("/")
    if root not in STORAGE_ROOTS:
        raise ValueError(f"storage must be one of {', '.join(STORAGE_ROOTS)}")
    return root


def _mkdir_p(ftp: SafeFTP, path: str) -> None:
    cur = ""
    for part in path.strip("/").split("/"):
        if not part:
            continue
        cur += "/" + part
        try:
            ftp.mkd(cur)
        except ftplib.error_perm:
            ftp.cwd(cur)


def _upload_one(ftp: SafeFTP, local: Path, remote: str, stage_at: int) -> str:
    parent = posixpath.dirname(remote) or "/"
    name = posixpath.basename(remote)
    _mkdir_p(ftp, parent)
    ftp.cwd(parent)
    listing = ftp.list_here()
    remote_size = listing.get(name)
    local_size = local.stat().st_size
    if (
        name not in ALWAYS_UPLOAD
        and isinstance(remote_size, int)
        and remote_size == local_size
        and local_size > 0
    ):
        return "skip"
    ftp.cwd(parent)
    if local_size >= stage_at:
        temporary = name + ".part"
        with local.open("rb") as fh:
            ftp.storbinary(f"STOR {temporary}", fh, blocksize=256 * 1024)
        try:
            ftp.rename(temporary, name)
        except Exception:
            try:
                ftp.delete(temporary)
            except ftplib.all_errors:
                pass
            raise
    else:
        with local.open("rb") as fh:
            ftp.storbinary(f"STOR {name}", fh, blocksize=64 * 1024)
    try:
        ftp.sendcmd(f"SITE CHMOD 777 {name}")
    except ftplib.all_errors:
        pass
    return "stor"


def iter_uploads(title_dir: Path, data_dir: Path, title_root: str, data_root: str) -> list[tuple[Path, str]]:
    uploads: list[tuple[Path, str]] = []

    def add_tree(local_root: Path, remote_root: str, skip_dirs: bool) -> None:
        if not local_root.is_dir():
            return
        for path in sorted(local_root.rglob("*")):
            if not path.is_file():
                continue
            rel = path.relative_to(local_root).as_posix()
            parts = rel.split("/")
            if skip_dirs and (parts[0] in SKIP_DIRS or (len(parts) > 1 and parts[0] in SKIP_DIRS)):
                continue
            if path.name == "param.json" and "sce_sys" in parts:
                continue
            uploads.append((path, posixpath.join(remote_root, rel)))

    add_tree(title_dir, title_root, skip_dirs=False)
    add_tree(data_dir, data_root, skip_dirs=True)
    param = title_dir / "sce_sys" / "param.json"
    if param.is_file():
        uploads.append((param, posixpath.join(title_root, "sce_sys", "param.json")))
    return uploads


def deploy(
    host: str,
    port: int,
    title_dir: Path,
    data_dir: Path,
    title_root: str,
    data_root: str,
    timeout: float = 30.0,
    stage_at: int = 1 << 20,
    ftp_factory=None,
) -> list[tuple[str, str]]:
    factory = ftp_factory or SafeFTP
    ftp = factory()
    ftp.connect(host, port, timeout=timeout)
    ftp.login("anonymous", "anonymous")
    ftp.set_pasv(True)
    done: list[tuple[str, str]] = []
    try:
        for local, remote in iter_uploads(title_dir, data_dir, title_root, data_root):
            how = _upload_one(ftp, local, remote, stage_at)
            done.append((how, remote))
    finally:
        try:
            ftp.quit()
        except Exception:
            ftp.close()
    return done
