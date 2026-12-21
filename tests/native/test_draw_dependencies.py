"""Exercise first demand and pending joins with synthetic shader reflection."""

from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[1] / "backends"
games = ("LZA", "NativeGames-harmonyos", "MKW", "KSA", "SW5", "OOT")
guard = None
for name in games:
    gfx = root / name / "native-harmonyos/overlay/android/gfx"
    raw = (gfx / "vk_draw_dependencies.h").read_bytes()
    if guard is None:
        guard = raw
    assert raw == guard
    src = (gfx / "vk_draw.c").read_text("utf8")
    start = src.index(
        "static VkPipeline pipe_get(vk_shader *vs, vk_shader *fs, int prim, VkPipelineLayout layout) {"
    )
    body = src[start : src.index("\n}", start)]
    assert '#include "vk_draw_dependencies.h"' in src[:start]
    assert body.index("if (s == PE_READY)") < body.index(
        "int must_finish = nx_draw_must_finish(capture, vs, fs);"
    )
    assert "!e->predicted && !must_finish ? pipe_fast_get(e)" in body
    assert "e->capture = capture;" in body and "pso_demand(e, capture);" in body
    assert body.count("e->predicted || must_finish ||") == (2 if name == "MKW" else 1)
    assert body.index("!nx_draw_must_finish(capture, vs, fs);") < body.index(
        "VkPipeline fast = async ?"
    )
    assert "if (async && !fast && nx_pso_known_demand(&e->k)) async = 0;" in body
    shader = (gfx / "vk_shader.c").read_text("utf8")
    if "tf_fs_build(" in shader:
        assert "fs->has_storage_writes = 1;" in shader
    assert "VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER" in shader
    assert "sh->has_storage_writes = 1;" in shader

# Build the production decision itself, independently of any SDK or phone.
code = r"""
#include <assert.h>
#include <stddef.h>
enum { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE=2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE=3,
       VK_DESCRIPTOR_TYPE_STORAGE_BUFFER=7, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER=5 };
typedef struct { int dtype; } vk_bind;
typedef struct { int has_storage_writes, nb; const vk_bind *b; } vk_shader;
#include "vk_draw_dependencies.h"
int main(void) {
    const vk_bind inputs[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER},
                              {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}};
    const vk_shader read = {0,3,inputs}, write = {1,2,inputs}, image = {0,4,inputs};
    const vk_shader feedback = {1,0,NULL};
    assert(!nx_draw_must_finish(0,&read,&read));
    assert(!nx_draw_must_finish(0,&read,NULL));
    assert(nx_draw_must_finish(1,&read,NULL));
    assert(nx_draw_must_finish(1,NULL,NULL));
    assert(nx_draw_must_finish(0,&write,NULL));
    assert(nx_draw_must_finish(0,&read,&write));
    assert(nx_draw_must_finish(0,&read,&feedback));
    assert(nx_draw_must_finish(0,&image,&read));
    assert(nx_draw_must_finish(0,&read,&image));
    return 0;
}
"""
with tempfile.TemporaryDirectory() as temp:
    path = Path(temp) / "dependencies.c"
    path.write_text(code, "utf8")
    dest = path.with_suffix("")
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-O2",
            "-I",
            str(gfx),
            str(path),
            "-o",
            str(dest),
        ],
        check=True,
    )
    subprocess.run([str(dest)], check=True)
print(
    "Draw dependencies: six backends, buffers, transform feedback, images, first use and pending paths passed"
)
