"""Build the isolated OOT virtual-memory owner tests against the shipped header."""

from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
overlay = here.parents[1] / "backends/OOT/native-harmonyos/overlay"
gfx = overlay / "android/gfx"
driver = (gfx / "nvn_vk.c").read_text("utf-8")
hle = (overlay / "third_party/d2r_gfx/gfx/nvn/hle_nvn.c").read_text("utf-8")
assert "mtl_oot_remember_physical(o);" in hle and "mtl_oot_forget_physical(o);" in hle
assert driver.index(
    "if (pool_gpu_quiet())", driver.index("static void pool_finalize_impl")
) < driver.index("if (donor) oot_donor_release(donor)")
begin = driver.index("int mtl_pool_alias(void *dst")
assert (
    driver.index("oot_donor_map(", begin)
    < driver.index("if (alias_at == dst)", begin)
    < driver.index("alias_replace(", begin)
)
with tempfile.TemporaryDirectory() as temp:
    exe = Path(temp) / "test"
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pthread",
            "-I",
            str(gfx),
            str(here / "test_oot_mapped_storage.c"),
            "-o",
            str(exe),
        ],
        check=True,
    )
    subprocess.run([str(exe)], check=True)
