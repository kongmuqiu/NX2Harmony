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

# Complete mode recreates handles without clearing the validated bits. Other
# modes and explicit lists preserve their ordinary skip policy.
draw = (gfx / "vk_draw.c").read_text("utf-8")
i = draw.index("    int refresh_handles =", draw.index("void vk_pipeline_prewarm("))
j = draw.index("    if (records && (refresh_handles", i)
policy = draw[i:j]
assert "if (!refresh_handles && (g_pw_done[i/8] >> (i%8) & 1)) continue;" in draw[j:]
check = (
    r"""
#include <assert.h>
static int refresh(int automatic,int g_ohos_wait_for_pso,unsigned g_pw_completed,unsigned g_pw_total) {
"""
    + policy
    + r"""
    return refresh_handles;
}
int main(void) {
    assert(refresh(1,1,1210,1210) && refresh(1,1,1,2048));
    assert(!refresh(1,1,1,2049) && !refresh(0,1,1,1210));
    assert(!refresh(1,0,1,1210) && !refresh(1,1,0,1210));
    return 0;
}
"""
)
with tempfile.TemporaryDirectory() as temp:
    (Path(temp) / "policy.c").write_text(check, "utf-8")
    subprocess.run(
        ["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "policy.c", "-o", "policy"],
        cwd=temp,
        check=True,
    )
    subprocess.run([str(Path(temp) / "policy")], cwd=temp, check=True)
print(
    "Ocarina complete-mode handle rebuild: restored, cold, explicit and budget checks passed."
)
