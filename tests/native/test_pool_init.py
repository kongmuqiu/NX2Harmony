"""Exercise the startup copy and fallback using the six deployed source fragments."""

from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[1] / "backends"
folders = ("NativeGames-harmonyos", "LZA", "OOT", "MKW", "KSA", "SW5")
header = None
with tempfile.TemporaryDirectory() as td:
    gen = Path(td) / "pool_init_slice.inc"
    binary = Path(td) / "test-init"
    for folder in folders:
        gfx = root / folder / "native-harmonyos/overlay/android/gfx"
        current = (gfx / "vk_pool_init.h").read_bytes()
        if header is None:
            header = current
        assert header == current
        s = (gfx / "nvn_vk.c").read_text(encoding="utf8")
        start = s.index("static int back_pool(")
        begin = s.index("ohos_export_pool:", start)
        export = s.index("    if (g_pool_mode == POOLS_OHOS && !imported)", begin)
        copy = s.index("    /* Move the contents in,", export)
        end = s.index("    e->fd = fd;", copy)
        assert "if (!probed && !imported" in s[end : end + 800]
        # Replace just the platform allocator between the two real fragments.
        code = (
            s[begin:export]
            + "    if (!imported) fd = export_buffer(e);\n"
            + s[copy:end]
        )
        gen.write_text(code, encoding="utf8")
        subprocess.run(
            [
                "gcc",
                "-std=c11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-DSPARSE={int('g_back_src' in code)}",
                "-I",
                str(gfx),
                "-I",
                td,
                str(here / "test_pool_init.c"),
                "-o",
                str(binary),
            ],
            check=True,
        )
        subprocess.run([str(binary)], check=True)
print(
    "Pool initialization: six backends, direct dma-buf sync, retry, map and sync fallback and sparse pages passed"
)
