"""Exercise the shipped local PSO progress policy without a device or title data."""

from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[1]
headers = set()
for name in ("MKW", "LZA", "KSA", "OOT", "SW5", "NativeGames-harmonyos"):
    gfx = root / "backends" / name / "native-harmonyos/overlay/android/gfx"
    headers.add((gfx / "vk_pso_progress.h").read_bytes())
    napi = (root / "backends" / name / "native-harmonyos/ohos/totk_napi.c").read_text(
        "utf-8"
    )
    page = (root / "backends" / name / "entry/src/main/ets/pages/Game.ets").read_text(
        "utf-8"
    )
    pos = napi.index("static napi_value SetForeground(")
    callback = napi[pos : napi.index("\n}", pos)]
    assert "if (vk_pcache_background) vk_pcache_background(!on);" in callback
    assert "vk_pcache_flush(" not in callback
    for event, flag in [("Show", "true"), ("Hide", "false")]:
        start = page.index(f"onPage{event}():")
        assert (
            f"totk.setForeground({flag});" in page[start : page.index("\n  }", start)]
        )

    draw = (gfx / "vk_draw.c").read_text("utf-8")
    assert (
        draw.index("nx_pso_restore_history(")
        < draw.index("nx_pso_plan(")
        < draw.index("nx_pso_resumed(")
    )
    assert "#define vk_pipeline_keys_saved nx_pso_original_saved" in draw
    assert "#undef vk_pipeline_keys_saved" in draw
    assert "nx_pso_prefix_done(g_pw_total)" in draw
assert len(headers) == 1
with tempfile.TemporaryDirectory() as temp:
    test = Path(temp) / "pso"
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
            str(here / "test_pso_progress.c"),
            "-o",
            str(test),
        ],
        check=True,
    )
    subprocess.run([str(test)], check=True)
print(
    "PSO progress: local appends, capture, frequency, invalidation, failed saves and explicit lists passed."
)
