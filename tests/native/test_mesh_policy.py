"""Exercise local compute selection without a renderer, game, or driver."""

from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2] / "backends"
policies = set()
for name in ["OOT", "MKW", "KSA", "SW5"]:
    folder = root / name / "native-harmonyos/overlay/android/gfx"
    src = (folder / "vk_compute.c").read_text("utf8")
    start = src.index("static int local_mesh_mode;")
    policies.add(src[start : src.index("\n}", start) + 2])
    assert "&& !e->requested && !vk_compute_mesh_mode(e->shader)" in src
    assert "vk_compute_mesh_mode(cs) != 2" in src
    assert "e->state == CP_FAILED && e->fails >= 2" in src
    assert src.index("local_mesh_mode = mode") < src.index("running = !pthread_create")
    assert "if (vk_compute_mesh_mode(k)) vk_compute_prepare(k);" in (folder / "vk_shader.c").read_text("utf8")
assert len(policies) == 1

source = (
    r"""
#include <stddef.h>
#include <assert.h>
#define TOTK_OHOS 1
typedef struct { int stage, mesh_stage; size_t spv_bytes; } vk_shader;
"""
    + policies.pop()
    + r"""
int main(void) {
    for (int m = 0; m <= 2; ++m) {
        local_mesh_mode = m;
        assert(vk_compute_mesh_mode(NULL) == 0);
        for (int role = 0; role <= 8; ++role) {
            vk_shader s = {5, role, 0};
            assert(vk_compute_mesh_mode(&s) == 0);
            for (unsigned bytes = 1; bytes <= 512u * 1024; bytes *= 2) {
                s.spv_bytes = bytes;
                assert(vk_compute_mesh_mode(&s) == (role == 6 || role == 7 ? m : 0));
            }
            s.spv_bytes++;
            assert(vk_compute_mesh_mode(&s) == 0);
            s.spv_bytes = 358400;
            s.stage = 1;
            assert(vk_compute_mesh_mode(&s) == 0);
        }
    }
    return 0;
}
"""
)
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    (path / "case.c").write_text(source, "utf8")
    subprocess.run(
        ["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "case.c", "-o", "test"], check=True, cwd=tmp
    )
    subprocess.run([str(path / "test")], check=True, cwd=tmp)
print("Task and mesh limits, non-mesh exclusion and completion policy passed.")
