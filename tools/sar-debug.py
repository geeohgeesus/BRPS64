#!/usr/bin/env python3
"""Host-side client for the PS5 debug port.

Examples:
  python3 tools/sar-debug.py --host 192.168.1.20 state
  python3 tools/sar-debug.py --host 192.168.1.20 tail
  python3 tools/sar-debug.py --host 192.168.1.20 canary
  python3 tools/sar-debug.py --host 192.168.1.20 read 0x1000 64
"""

from __future__ import annotations

import argparse
import socket
import sys


def _readline(sock: socket.socket) -> str:
    buf = bytearray()
    while True:
        chunk = sock.recv(1)
        if not chunk:
            raise ConnectionError("debug connection closed")
        if chunk == b"\n":
            return buf.decode("utf-8", "replace")
        if chunk != b"\r":
            buf += chunk
            if len(buf) > 16384:
                raise ConnectionError("debug reply is too long")


def _command(sock: socket.socket, line: str) -> list[str]:
    sock.sendall((line + "\n").encode())
    out = []
    while True:
        reply = _readline(sock)
        if reply == ".":
            return out
        out.append(reply)


def _connect(host: str, port: int) -> socket.socket:
    sock = socket.create_connection((host, port), timeout=5)
    sock.settimeout(5)
    hello = _readline(sock)
    if not hello.startswith("HELLO "):
        raise ConnectionError(f"unexpected greeting {hello!r}")
    return sock


def _canary(sock: socket.socket) -> str:
    regions = _command(sock, "REGIONS")
    base = None
    for line in regions:
        if "name=canary" not in line:
            continue
        for part in line.split():
            if part.startswith("base="):
                base = int(part.split("=", 1)[1], 16)
    if base is None:
        raise ConnectionError("no canary region")
    reply = _command(sock, f"READ {base:#x} 9")
    if len(reply) < 2 or not reply[0].startswith("OK "):
        raise ConnectionError("canary read failed: " + " | ".join(reply))
    return bytes.fromhex(reply[1]).decode("ascii", "replace")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Talk to the sar-ps5 debug port")
    parser.add_argument("--host", required=True)
    parser.add_argument("--port", type=int, default=9074)
    parser.add_argument(
        "command",
        nargs="?",
        default="state",
        choices=("state", "tail", "log", "regions", "canary", "read", "ping", "crash-test"),
    )
    parser.add_argument("address", nargs="?")
    parser.add_argument("length", nargs="?")
    args = parser.parse_args(argv)
    sock = _connect(args.host, args.port)
    try:
        if args.command == "tail":
            sock.settimeout(None)
            sock.sendall(b"TAIL\n")
            while True:
                print(_readline(sock), flush=True)
        elif args.command == "canary":
            text = _canary(sock)
            print(text)
            if not text.startswith("SARPS5OK"):
                return 1
        elif args.command == "read":
            if not args.address or not args.length:
                print("read needs an address and a length", file=sys.stderr)
                return 2
            for line in _command(sock, f"READ {args.address} {args.length}"):
                print(line)
        elif args.command == "crash-test":
            for line in _command(sock, "CRASHTEST CONFIRM"):
                print(line)
        else:
            word = {"state": "STATE", "log": "LOG", "regions": "REGIONS", "ping": "PING"}[args.command]
            for line in _command(sock, word):
                print(line)
    finally:
        sock.close()
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ConnectionError, OSError, TimeoutError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        raise SystemExit(1)
