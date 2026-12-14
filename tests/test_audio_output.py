from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class AudioOutputTest(unittest.TestCase):
    def test_device_receives_stereo_pcm(self):
        root = Path(__file__).resolve().parents[1]
        compiler = shutil.which("clang") or shutil.which("cc")
        self.assertTrue(compiler)
        with tempfile.TemporaryDirectory() as temp:
            output = Path(temp) / "audio-test"
            subprocess.run([compiler, "-std=c11", "-O2", "-pthread",
                            "-I", str(root / "ps5host/include"), str(root / "ps5host/src/ps5_audio.c"),
                            str(root / "tests/test_audio_output.c"), "-o", str(output)], check=True)
            subprocess.run([str(output)], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
