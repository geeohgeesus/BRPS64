import os
import platform
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


def limit_briefing_memory():
    import resource
    # A 512 MiB address-space budget catches committing 8 MiB for every task.
    soft, hard = resource.getrlimit(resource.RLIMIT_AS)
    budget = 512 << 20
    if soft != resource.RLIM_INFINITY:
        budget = min(soft, budget)
    resource.setrlimit(resource.RLIMIT_AS, (budget, hard))


class FiberPlatformTest(unittest.TestCase):
    def test_reused_game_task_slots(self):
        root = Path(__file__).resolve().parents[1]
        compiler = os.environ.get("CXX") or shutil.which("clang++-18") or shutil.which("c++")
        self.assertTrue(compiler, "A C++17 compiler is required for the task regression")
        with tempfile.TemporaryDirectory() as temp:
            exe = Path(temp) / "test_parked_tasks"
            subprocess.run([compiler, "-std=c++17", "-O2", str(root / "tests/test_parked_tasks.cpp"),
                            "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True, timeout=20)

    def test_migrating_game_task(self):
        root = Path(__file__).resolve().parents[1]
        compiler = os.environ.get("CXX") or shutil.which("clang++-18") or shutil.which("c++")
        self.assertTrue(compiler, "A C++17 compiler is required for the fiber regression")
        with tempfile.TemporaryDirectory() as temp:
            exe = Path(temp) / "test_fibers"
            graphics = root / "runtime/graphics"
            backends = {"posix": []}
            if platform.machine().lower() in {"x86_64", "amd64"} and platform.system() in {"Linux", "FreeBSD"}:
                backends["console"] = ["-DSAR_FIBER_FCONTEXT"] + [
                    str(graphics / "boost_context" / f"{symbol}_x86_64_sysv_elf_gas.S")
                    for symbol in ("make", "jump")
                ]
            for name, extra in backends.items():
                with self.subTest(backend=name):
                    subprocess.run([compiler, "-std=c++17", "-O2", "-pthread",
                                    "-I", str(graphics), str(root / "tests/test_fiber_platform.cpp"),
                                    *extra, "-o", str(exe)], check=True)
                    subprocess.run([str(exe)], check=True, timeout=20)
                    limit = limit_briefing_memory if platform.system() in {"Linux", "FreeBSD"} else None
                    subprocess.run([str(exe), "--briefing"], preexec_fn=limit, check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
