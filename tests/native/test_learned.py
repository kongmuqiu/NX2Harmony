from pathlib import Path
import os
import subprocess
import tempfile

r = Path(__file__).resolve().parents[2]
headers = [
    r / "backends" / name / "native-harmonyos/overlay/android/gfx"
    for name in ["OOT", "NativeGames-harmonyos"]
]
assert len({(p / "vk_learned_bc.h").read_bytes() for p in headers}) == 1
with tempfile.TemporaryDirectory(prefix="render-lab-") as dd:
    d = Path(dd)
    prog = d / "check"
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Werror",
            "-Wextra",
            "-pthread",
            "-I",
            str(headers[0]),
            str(r / "tests/native/test_learned.c"),
            "-o",
            str(prog),
        ],
        check=True,
    )

    def run(case, disabled=False):
        env = {**os.environ, "TOTK_OHOS_BC_LEARN": "0" if disabled else "1"}
        subprocess.run([str(prog), case], cwd=d, check=True, timeout=12, env=env)

    run("write")
    run("read")
    run("limit")
    run("disabled", True)
    p = d / "check.learn-r8-v1.bin"
    data = p.read_bytes()
    assert len(data) == 4 * (48 + 64)
    p.write_bytes(data + b"\0" * 16)
    run("tail")
    z = bytearray(data)
    z[48] ^= 2
    p.write_bytes(z)
    run("corrupt")
    assert p.read_bytes() == z
    p.write_bytes(data)
    prog = d / "with-reserve"
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Werror",
            "-Wextra",
            "-pthread",
            "-DNXBC_SMALL_STORE=3800",
            "-DNXBC_SMALL_ITEM=64",
            "-I",
            str(headers[1]),
            str(r / "tests/native/test_learned.c"),
            "-o",
            str(prog),
        ],
        check=True,
    )
    supplementary = d / "check.learn-small-v1.bin"
    run("small-add")
    delta = supplementary.read_bytes()
    assert len(delta) == 48 + 64
    run("small-read")
    assert supplementary.read_bytes() == delta
    supplementary.write_bytes(delta + b"partial")
    run("small-tail")
    assert supplementary.read_bytes() == delta + b"partial"
    for invalid in (b"unknown", b"X" * 3801):
        supplementary.write_bytes(invalid)
        run("small-unknown")
        assert supplementary.read_bytes() == invalid
    assert p.read_bytes() == data
print(
    "bounded cache and concurrent append, restart, disabled mode, partial tail and bad slice OK"
)
