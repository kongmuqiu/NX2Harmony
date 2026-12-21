"""Run optional Linux CPU checks with gcc, Python 3 and zlib. No title data."""

from pathlib import Path
import subprocess
import sys
import tempfile

here = Path(__file__).resolve().parent
backends = here.parents[1] / "backends"
for t in [
    "test_request_io.py",
    "test_settings_input.py",
    "test_sw5_lifetime.py",
    "test_sw5_prewarm.py",
    "test_oot_labels.py",
    "test_totk_feedback.py",
    "test_totk_reuse.py",
    "test_za_upload.py",
    "test_mkw_snorm.py",
    "test_pc_bc.py",
    "test_learned.py",
    "test_pool_reuse.py",
    "test_pool_init.py",
    "test_pool_restore.py",
    "test_pool_remap.py",
    "test_pso_progress.py",
    "test_pso_first_use.py",
    "test_known_demand.py",
    "test_draw_dependencies.py",
    "test_dummy_texture.py",
    "test_oot_mapped_storage.py",
    "test_complete_handles.py",
    "test_mesh_policy.py",
    "test_overlay_times.py",
    "test_mesh_persistence.py",
]:
    subprocess.run([sys.executable, "-I", "-B", str(here / t)], check=True)
with tempfile.TemporaryDirectory() as temp:
    p = Path(temp) / "test"
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(backends / "LZA/native-harmonyos/overlay/android/gfx"),
            str(here / "test_za_glyph.c"),
            "-o",
            str(p),
        ],
        check=True,
    )
    subprocess.run([str(p)], check=True)
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(backends / "LZA/native-harmonyos/overlay/android/gfx"),
            str(here / "test_za_anchor.c"),
            "-o",
            str(p),
            "-lm",
        ],
        check=True,
    )
    subprocess.run([str(p)], check=True)

    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(backends / "LZA/native-harmonyos/overlay/android/gfx"),
            str(here / "test_pool_index.c"),
            "-o",
            str(p),
        ],
        check=True,
    )
    subprocess.run([str(p)], check=True)
    for backend in ["LZA", "OOT", "KSA", "MKW", "SW5", "NativeGames-harmonyos"]:
        directory = backends / backend / "native-harmonyos/overlay/android/gfx"
        assert (directory / "vk_screen_fit.h").read_bytes() == (
            backends / "LZA/native-harmonyos/overlay/android/gfx/vk_screen_fit.h"
        ).read_bytes()
        assert (directory / "vk_draw.c").read_text(encoding="utf8").count(
            "nx_screen_rect(totk_ohos_screen_mode()"
        ) == 2
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(directory),
            str(here / "test_screen_fit.c"),
            "-lm",
            "-o",
            str(p),
        ],
        check=True,
    )
    subprocess.run([str(p)], check=True)

    for backend in ["LZA", "OOT", "KSA", "MKW", "SW5", "NativeGames-harmonyos"]:
        folder = backends / backend / "native-harmonyos/overlay/android/gfx"
        assert (folder / "vk_pso_plan.h").read_bytes() == (directory / "vk_pso_plan.h").read_bytes()
        source = (folder / "vk_draw.c").read_text(encoding="utf8")
        assert "uint32_t i = slots ? slots[j] : j;" in source
        assert "e->list_index = i+1;" in source
        assert "nx_pso_resumed(slots, g_pw_total, g_pw_done)" in source
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(directory),
            str(here / "test_pso_plan.c"),
            "-o",
            str(p),
        ],
        check=True,
    )
    subprocess.run([str(p)], check=True)

    stages = backends / "LZA/native-harmonyos/overlay/android/gfx"
    for name in ["LZA", "NativeGames-harmonyos"]:
        current = backends / name / "native-harmonyos/overlay/android/gfx"
        assert (current / "vk_stage_sets.h").read_bytes() == (stages / "vk_stage_sets.h").read_bytes()
        c = (current / "vk_draw.c").read_text("utf8")
        assert "nx_stage_update(sh, set, info);" in c and "nx_stage_update(sh, replay_set, info);" in c
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-O2",
            "-I",
            str(stages),
            str(here / "test_stage_sets.c"),
            "-o",
            str(p),
        ],
        check=True,
    )
    subprocess.run([str(p)], check=True)

with tempfile.TemporaryDirectory() as temp:
    out = Path(temp) / "mkw"
    folder = backends / "MKW/native-harmonyos/overlay/android/gfx"
    subprocess.run(
        [
            "gcc",
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(folder),
            str(here / "test_mkw_restore.c"),
            "-o",
            str(out),
        ],
        check=True,
    )
    subprocess.run([str(out)], check=True)
