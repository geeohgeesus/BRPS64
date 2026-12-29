from __future__ import annotations

import argparse
import sys
from pathlib import Path

from builder import __version__
from builder.ftp_deploy import deploy, normalize_storage
from builder.identify import DumpError, identify_dump
from builder.nup import NupError
from builder.pipeline import build_product, plan_steps
from builder.ps5_link import LinkError
from builder.sdk import SdkError, ensure_sdk
from builder.title import console_data_root, console_title_root, load_title


def _cmd_doctor(_args: argparse.Namespace) -> int:
    title = load_title()
    print(f"sar-ps5-builder {__version__}")
    print(f"python {sys.version.split()[0]}")
    print(f"title {title['title_id']}  data /data/{title['data_dir_name']}")
    print(f"game {title['game_title_id']} update {title['game_version_name']} (v{title['game_version']})")
    from shutil import which

    print(f"zstd {which('zstd') or 'MISSING'}")
    from builder.upstream import lift_module_report

    for line in lift_module_report():
        print(f"lift {line}")
    try:
        sdk = ensure_sdk(download=False)
        print(f"sdk {sdk}")
    except SdkError as exc:
        print(f"sdk not installed ({exc})")
    return 0


def _cmd_plan(args: argparse.Namespace) -> int:
    for step in plan_steps(args.lift, args.shaders):
        print(f"- {step}")
    if args.nup:
        report = identify_dump(args.nup)
        print(f"identified {report.path} versions {report.versions}")
    return 0


def _cmd_identify(args: argparse.Namespace) -> int:
    report = identify_dump(args.nup)
    print(f"title_id={report.title_id:016X}")
    print(f"versions={','.join(str(v) for v in report.versions)}")
    print(f"patch_index={report.patch_index}")
    return 0


def _cmd_build(args: argparse.Namespace) -> int:
    if bool(args.shell) == bool(args.nup):
        print("pass exactly one of --shell or --nup", file=sys.stderr)
        return 2
    _title, _data, status = build_product(
        nup=Path(args.nup) if args.nup else None,
        out=Path(args.out),
        sdk=Path(args.sdk) if args.sdk else None,
        radv=not args.no_radv,
        lift=args.lift,
        shaders=args.shaders,
        jobs=args.jobs,
        storage=normalize_storage(args.storage),
        download_sdk=not args.no_download,
        force_lift=args.force_lift,
    )
    return status


def _cmd_deploy(args: argparse.Namespace) -> int:
    title = load_title()
    storage = normalize_storage(args.storage)
    title_dir = Path(args.title_dir) if args.title_dir else Path(args.out) / title["title_id"]
    data_dir = Path(args.data_dir) if args.data_dir else Path(args.out) / title["data_dir_name"]
    done = deploy(
        args.host,
        args.port,
        title_dir,
        data_dir,
        console_title_root(title, storage),
        console_data_root(title, storage),
        timeout=args.timeout,
    )
    for how, remote in done:
        print(f"{how} {remote}")
    return 0


def _cmd_fetch(_args: argparse.Namespace) -> int:
    from builder.upstream import ensure_upstream

    print(ensure_upstream())
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python3 -m builder")
    sub = parser.add_subparsers(dest="cmd", required=True)

    doctor = sub.add_parser("doctor", help="show the toolchain")
    doctor.set_defaults(func=_cmd_doctor)

    plan = sub.add_parser("plan", help="print the build steps")
    plan.add_argument("--nup")
    plan.add_argument("--lift", action="store_true")
    plan.add_argument("--shaders", action="store_true")
    plan.set_defaults(func=_cmd_plan)

    identify = sub.add_parser("identify", help="check a .nup without extracting it")
    identify.add_argument("nup")
    identify.set_defaults(func=_cmd_identify)

    build = sub.add_parser("build", help="build the loose PS5 folders")
    build.add_argument("--shell", action="store_true", help="runtime only, no game dump")
    build.add_argument("--nup", help=f"decrypted .nup of update {load_title()['game_version_name']}")
    build.add_argument("--out", default="out")
    build.add_argument("--sdk")
    build.add_argument("--no-radv", action="store_true", help="do not link Mesa RADV")
    build.add_argument("--lift", action="store_true", help="run the upstream recompiler (experimental)")
    build.add_argument("--shaders", action="store_true", help="run the upstream shader translator")
    build.add_argument("--jobs", type=int, default=4)
    build.add_argument("--force-lift", action="store_true", help="redo preparer steps even if their mark matches")
    build.add_argument("--storage", default="/data")
    build.add_argument("--no-download", action="store_true")
    build.set_defaults(func=_cmd_build)

    deploy_p = sub.add_parser("deploy", help="upload over FTP (CWD + MLSD, never KILL)")
    deploy_p.add_argument("--host", required=True)
    deploy_p.add_argument("--port", type=int, default=2121)
    deploy_p.add_argument("--out", default="out")
    deploy_p.add_argument("--title-dir")
    deploy_p.add_argument("--data-dir")
    deploy_p.add_argument("--storage", default="/data")
    deploy_p.add_argument("--timeout", type=float, default=30.0)
    deploy_p.set_defaults(func=_cmd_deploy)

    fetch = sub.add_parser("fetch-upstream", help="clone the pinned SpaceAnimalsRecomp commit")
    fetch.set_defaults(func=_cmd_fetch)

    args = parser.parse_args(argv)
    try:
        return int(args.func(args))
    except (DumpError, NupError, SdkError, LinkError, ValueError, RuntimeError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
