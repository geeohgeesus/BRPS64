"""Build the static CPython runtime used by the on-console translators."""

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
# Some FreeBSD declarations and import stubs exist in the SDK even though
# these calls are unavailable to the embedded interpreter on the console.
UNAVAILABLE_CALLS = """
chown chroot clock_settime faccessat fchdir fchown fchownat fdopendir fexecve
fork fpathconf fstatat futimesat getloadavg getpgid getpgrp getpwnam_r
getresgid getresuid lchflags lchmod lchown linkat lutimes memfd_create
mkdirat mkfifo mkfifoat mknod mknodat openat pathconf pipe2 posix_fadvise
posix_spawn posix_spawnp readlinkat renameat setgid setpgid setresgid
setresuid setsid strsignal symlinkat times umask unlinkat utimensat vfork wait4
""".split()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", required=True, type=Path, help="CPython 3.12.8 with the BRPS64 patch applied")
    parser.add_argument("--build", required=True, type=Path, help="Output directory for the target build")
    parser.add_argument("--kit", type=Path, default=ROOT / ".deps/ps5-kit")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    args = parser.parse_args()
    src = args.source.resolve()
    build = args.build.resolve()
    modules = build / "Modules"
    modules.mkdir(parents=True, exist_ok=True)
    (modules / "Setup.local").write_text(
        "*static*\n_struct _struct.c\nmmap mmapmodule.c\n_bisect _bisectmodule.c\n\n*disabled*\npwd\n"
    )
    env = dict(os.environ, BRPS64_PS5_KIT=str(args.kit.resolve()),
               CC=shlex.join([sys.executable, str(ROOT / "tools/cpython_cc.py")]),
               CFLAGS="-O2 -fPIC -ffunction-sections -fdata-sections",
               ac_cv_file__dev_ptmx="no", ac_cv_file__dev_ptc="no", ac_cv_buggy_getaddrinfo="no")
    subprocess.run([
        src / "configure", "--host=x86_64-unknown-freebsd13.0", "--build=x86_64-pc-linux-gnu",
        f"--with-build-python={sys.executable}", "--disable-shared", "--disable-ipv6",
        "--disable-test-modules", "--without-ensurepip", "--without-doc-strings", "--with-static-libpython",
    ], cwd=build, env=env, check=True)
    header = build / "pyconfig.h"
    config = header.read_text()
    for name in UNAVAILABLE_CALLS:
        macro = "HAVE_" + name.upper()
        config = config.replace(f"#define {macro} 1\n", f"/* #undef {macro} */\n")
    alias = "#define isatty brp_python_isatty"
    if alias not in config:
        config += "\n" + alias + "\n"
    header.write_text(config)
    subprocess.run(["make", f"-j{args.jobs}", "libpython3.12.a"], cwd=build, env=env, check=True)


if __name__ == "__main__":
    main()
