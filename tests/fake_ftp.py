"""Minimal FTP server: CWD, MLSD, PASV, STOR. Records every command verb."""

from __future__ import annotations

import socket
import threading
from pathlib import Path


class FakeFtp:
    def __init__(self) -> None:
        self.files: dict[str, bytes] = {}
        self.dirs: set[str] = {"/"}
        self.verbs: list[str] = []
        self._ctrl = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._ctrl.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._ctrl.bind(("127.0.0.1", 0))
        self._ctrl.listen(4)
        self.port = self._ctrl.getsockname()[1]
        self._stop = False
        self._thread = threading.Thread(target=self._accept, daemon=True)
        self._thread.start()

    def close(self) -> None:
        self._stop = True
        try:
            socket.create_connection(("127.0.0.1", self.port), timeout=1).close()
        except OSError:
            pass
        self._ctrl.close()

    def _accept(self) -> None:
        while not self._stop:
            try:
                conn, _addr = self._ctrl.accept()
            except OSError:
                return
            if self._stop:
                conn.close()
                return
            threading.Thread(target=self._session, args=(conn,), daemon=True).start()

    def _session(self, conn: socket.socket) -> None:
        cwd = "/"
        pasv: socket.socket | None = None
        pending_from: str | None = None

        def send(line: str) -> None:
            conn.sendall((line + "\r\n").encode())

        def norm(path: str) -> str:
            if not path.startswith("/"):
                path = cwd.rstrip("/") + "/" + path
            parts: list[str] = []
            for part in path.split("/"):
                if part in ("", "."):
                    continue
                if part == "..":
                    if parts:
                        parts.pop()
                    continue
                parts.append(part)
            return "/" + "/".join(parts) if parts else "/"

        send("220 ready")
        buf = b""
        try:
            while not self._stop:
                chunk = conn.recv(4096)
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    line = raw.decode("utf-8", "replace").strip()
                    if not line:
                        continue
                    verb, _, arg = line.partition(" ")
                    verb = verb.upper()
                    self.verbs.append(verb)
                    if verb == "USER":
                        send("331 anonymous ok")
                    elif verb == "PASS":
                        send("230 logged in")
                    elif verb in {"TYPE", "NOOP", "SYST"}:
                        send("200 ok")
                    elif verb == "FEAT":
                        send("211-features")
                        send(" MLSD")
                        send("211 end")
                    elif verb == "PWD":
                        send(f'257 "{cwd}"')
                    elif verb == "CWD":
                        target = norm(arg)
                        if target not in self.dirs and not any(p.startswith(target + "/") for p in self.files):
                            # Allow cwd into a directory we have not created yet if a file lives under it.
                            if target not in self.dirs:
                                send("550 missing")
                                continue
                        cwd = target
                        self.dirs.add(cwd)
                        send("250 CWD")
                    elif verb == "MKD":
                        target = norm(arg)
                        self.dirs.add(target)
                        parent = target.rsplit("/", 1)[0] or "/"
                        self.dirs.add(parent)
                        send(f'257 "{target}" created')
                    elif verb == "PASV":
                        if pasv:
                            pasv.close()
                        pasv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                        pasv.bind(("127.0.0.1", 0))
                        pasv.listen(1)
                        port = pasv.getsockname()[1]
                        send(f"227 Entering Passive Mode (127,0,0,1,{port // 256},{port % 256})")
                    elif verb == "MLSD":
                        if pasv is None:
                            send("425 use PASV")
                            continue
                        send("150 listing")
                        data, _addr = pasv.accept()
                        pasv.close()
                        pasv = None
                        here = norm(arg) if arg else cwd
                        lines = []
                        prefix = here.rstrip("/")
                        names: dict[str, tuple[str, int]] = {}
                        for path, blob in self.files.items():
                            parent = path.rsplit("/", 1)[0] or "/"
                            if parent == prefix or (prefix == "/" and parent == "/"):
                                names[path.rsplit("/", 1)[1]] = ("file", len(blob))
                        for directory in self.dirs:
                            parent = directory.rsplit("/", 1)[0] or "/"
                            name = directory.rsplit("/", 1)[1]
                            if directory != "/" and parent == (prefix or "/"):
                                names[name] = ("dir", 0)
                        for name, (kind, size) in sorted(names.items()):
                            if kind == "dir":
                                lines.append(f"type=dir;perm=el; {name}")
                            else:
                                lines.append(f"type=file;size={size};perm=r; {name}")
                        payload = ("\r\n".join(lines) + ("\r\n" if lines else "")).encode()
                        data.sendall(payload)
                        data.close()
                        send("226 MLSD done")
                    elif verb == "STOR":
                        if pasv is None:
                            send("425 use PASV")
                            continue
                        send("150 ok")
                        data, _addr = pasv.accept()
                        pasv.close()
                        pasv = None
                        blob = bytearray()
                        while True:
                            piece = data.recv(1 << 16)
                            if not piece:
                                break
                            blob += piece
                        data.close()
                        target = norm(arg)
                        parent = target.rsplit("/", 1)[0] or "/"
                        self.dirs.add(parent)
                        self.files[target] = bytes(blob)
                        send("226 stored")
                    elif verb == "SIZE":
                        target = norm(arg)
                        if target not in self.files:
                            send("550 missing")
                        else:
                            send(f"213 {len(self.files[target])}")
                    elif verb == "RNFR":
                        pending_from = norm(arg)
                        send("350 ready")
                    elif verb == "RNTO":
                        target = norm(arg)
                        if pending_from and pending_from in self.files:
                            self.files[target] = self.files.pop(pending_from)
                        pending_from = None
                        send("250 renamed")
                    elif verb == "DELE":
                        self.files.pop(norm(arg), None)
                        send("250 deleted")
                    elif verb == "SITE":
                        send("502 SITE not required")
                    elif verb == "QUIT":
                        send("221 bye")
                        break
                    elif verb == "KILL":
                        send("500 refused")
                    else:
                        send("502 unknown")
        finally:
            conn.close()
            if pasv:
                pasv.close()
