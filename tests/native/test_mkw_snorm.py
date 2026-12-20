"""Exercise the MKW colour-read policy with synthetic device flags."""
from pathlib import Path
import subprocess
import tempfile

gfx = Path(__file__).resolve().parents[2] / "backends/MKW/native-harmonyos/overlay/android/gfx"
src = (gfx / "nvn_vk.c").read_text("utf8")
draw = (gfx / "vk_draw.c").read_text("utf8")


def section(begin, end):
    i = src.index(begin)
    return src[i : src.index(end, i)]


# A transient fragment twin has no standalone cache identity.
collect = draw[draw.index("static void pso_collect_checked(") :]
assert collect.index("->snorm_out) return;") < collect.index("pso_encode(&record->k")
block = draw[draw.index("if (R.snorm_mask && sh[1]") :]
assert "g_stat_skips[4]" not in block[: block.index("vk_sparse_rt_unbound_mode() == 1") + 160]
assert "g_snorm_output_skipped" in block and "g_sparse_target_skipped" in block
assert "[target-skips]" in draw and "[snorm-blend]" in draw
source = (
    r"""
#include <assert.h>
#include <string.h>
#include <stdlib.h>
static int active(const char *snb_env, const char *gpu, int ext, int read, int fast, int library) {
    struct {
        struct { const char *deviceName; } props;
        int snorm_blend, has_pipeline_library;
    } V = {{gpu}, 0, library};
    struct { int shaderTileImageColorReadAccess; } f_tile = {read};
    struct { int shaderTileImageCoherentReadAccelerated; } tp = {fast};
"""
    + section("    int snb_auto =", "    if (snb_want) LINK(f_tile")
    + section("        V.snorm_blend = snb_want", "        f_tile.shaderTileImageDepthReadAccess")
    + r"""
    return V.snorm_blend;
}
int main(void) {
    for (int i = 0; i < 16; i++) {
        int ext = i&1, read = i&2, fast = i&4, lib = i&8;
        int supported = ext && read && !lib;
        assert(active(NULL, "Maleoon 935", ext, read, fast, lib) == (supported && fast));
        assert(active("", "Maleoon 935", ext, read, fast, lib) == (supported && fast));
        assert(!active(NULL, "other", ext, read, fast, lib));
        assert(!active("0", "Maleoon 935", ext, read, fast, lib));
        assert(!active("invalid", "Maleoon 935", ext, read, fast, lib));
        assert(active("1", "other", ext, read, fast, lib) == supported);
    }
    return 0;
}
"""
)
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "snorm"
    subprocess.run(
        ["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-x", "c", "-", "-o", str(exe)],
        input=source,
        text=True,
        check=True,
    )
    subprocess.run([str(exe)], check=True)
print("MKW SNORM capability checks, overrides, cache isolation and separate reporting passed.")
