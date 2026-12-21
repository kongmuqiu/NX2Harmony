"""Compile the real placeholder image/view choices against synthetic Vulkan types."""
from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[1] / "backends"
bodies = set()
for title in ("SW5", "KSA", "OOT", "LZA", "MKW", "NativeGames-harmonyos"):
    text = (root / title / "native-harmonyos/overlay/android/gfx/vk_res.c").read_text("utf-8")
    start = text.index("    static VkImageView views[11][2];")
    bodies.add(text[start:text.index("\n}", start)])
assert len(bodies) == 1
body = bodies.pop()
# Keep the actual cache, format, shape, flags and subresource selections.
# Replace the physical allocation and upload with one synthetic handle.
a = body.index("        VKCHECK(vkCreateImage(")
b = body.index("\n    }", a)
body = body[:a] + """        assert(++allocated <= 6);
        images[allocated] = ci;
        imgs[slot][ii] = allocated;
        (void)mems;""" + body[b:]
body = body.replace("VKCHECK(vkCreateImageView(V.dev, &vi, NULL, &views[t][ii]));",
                    "created[++count] = vi; views[t][ii] = count;")

test = r"""
#include <assert.h>
typedef unsigned VkImageView, VkImage, VkImageViewType, vk_alloc;
enum {
    VK_IMAGE_TYPE_1D, VK_IMAGE_TYPE_2D, VK_IMAGE_TYPE_3D,
    VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_3D,
    VK_IMAGE_VIEW_TYPE_1D_ARRAY, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_CUBE,
    VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
    VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_UNORM,
    VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT,
    VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_USAGE_TRANSFER_DST_BIT
};
typedef struct { unsigned type, flags, imageType, format, extent[3], mipLevels, arrayLayers, samples,
                          tiling, usage; } VkImageCreateInfo;
typedef struct { unsigned type, image, viewType, format, subresourceRange[5]; } VkImageViewCreateInfo;
static VkImageCreateInfo images[7];
static VkImageViewCreateInfo created[23];
static unsigned allocated, count;
static VkImageView make(int target, int is_int) {
BODY
}
int main(void) {
    const unsigned want[] = {VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_3D,
        VK_IMAGE_VIEW_TYPE_1D_ARRAY, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_2D,
        VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE,
        VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, VK_IMAGE_VIEW_TYPE_2D};
    for (int i = 0; i < 2; ++i) for (int t = 0; t <= 10; ++t) {
        unsigned handle = make(t,i);
        assert(handle && make(t,i) == handle);
        VkImageViewCreateInfo v = created[handle];
        VkImageCreateInfo a = images[v.image];
        int cube = t == 8 || t == 9;
        int flat = t == 0 || t == 3;
        assert(a.imageType == (flat ? VK_IMAGE_TYPE_1D : t == 2 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D));
        assert(a.flags == (flat || t == 2 ? 0 : VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT));
        assert(a.extent[0] == 1 && a.extent[1] == 1 && a.extent[2] == 1);
        assert(v.viewType == want[t] && v.format == a.format);
        assert(v.format == (i ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R8G8B8A8_UNORM));
        assert(v.subresourceRange[4] == (cube ? 6u : 1u) && v.subresourceRange[4] <= a.arrayLayers);
    }
    assert(make(-1,0) == make(1,0) && make(11,1) == make(1,1));
    assert(allocated == 6 && count == 22);
    return 0;
}
""".replace("BODY", body)
with tempfile.TemporaryDirectory() as temp:
    source = Path(temp) / "placeholder.c"
    exe = Path(temp) / "placeholder"
    source.write_text(test, encoding="utf-8")
    subprocess.run(["gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("Placeholder dimensions, array layers, formats and lazy reuse passed.")
