"""Run optional Linux CPU checks with gcc, Python 3 and zlib. No title data."""

from pathlib import Path
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
backends = here.parents[1] / "backends"
for t in [
    "test_request_io.py",
    "test_sw5_lifetime.py",
    "test_pc_bc.py",
    "test_learned.py",
    "test_pool_reuse.py",
]:
    subprocess.run([sys.executable, "-I", "-B", str(here / t)], check=True)
with tempfile.TemporaryDirectory() as temp:
    p = Path(temp) / "test"
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(backends / "LZA/native-harmonyos/overlay/android/gfx"),
            str(here / "test_za_anchor.c"),
            "-o",
            str(p),
            "-lm",
        ],
        check=True,
    )
    subprocess.run([str(p)], check=True)

    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(backends / "LZA/native-harmonyos/overlay/android/gfx"),
            str(here / "test_pool_index.c"),
            "-o",
            str(p),
        ],
        check=True,
    )
    subprocess.run([str(p)], check=True)
