from pathlib import Path
import os, subprocess, tempfile

r = Path(__file__).resolve().parents[2]
headers = [
    r / "backends" / name / "native-harmonyos/overlay/android/gfx" for name in ["OOT", "NativeGames-harmonyos"]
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
print("bounded cache and concurrent append, restart, disabled mode, partial tail and bad slice OK")
