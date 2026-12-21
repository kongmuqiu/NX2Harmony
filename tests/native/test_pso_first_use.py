"""Run the local first-use policy with synthetic data only."""

from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
gfx = here.parents[1] / "backends/NativeGames-harmonyos/native-harmonyos/overlay/android/gfx"
draw = (gfx / "vk_draw.c").read_text("utf8")
assert "int learn = local && !path && current_cache && g_pso_collect" in draw
assert draw.index("nx_pso_plan(") < draw.index("nx_use_init(") < draw.index("nx_pso_resumed(")
assert "pso_collect_success(e);\n        nx_use_collected(e);" in draw
assert "pso_demand(e, capture);\n        nx_use_request(e);" in draw
assert "e->requested = 1;\n    nvn_hm_put(&g_pipes" in draw
assert "e->list_index = i+1;" in draw
with tempfile.TemporaryDirectory() as temp:
    test = Path(temp) / "first-use"
    subprocess.run(
        ["gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
         "-I", str(gfx), str(here / "test_pso_first_use.c"), "-o", str(test)],
        check=True,
    )
    subprocess.run([str(test)], cwd=temp, check=True)

mkw = here.parents[1] / "backends/MKW/native-harmonyos/overlay/android/gfx"
assert (mkw / "vk_pso_first_use.h").read_bytes() == (gfx / "vk_pso_first_use.h").read_bytes()
source = (mkw / "vk_draw.c").read_text("utf8")
assert "recent ? nx_previous.seen : NULL" in source
assert source.index("e->collected = record->collected;") < source.index("nx_use_collected(e);", source.index("pso_collect_success(record);"))
assert "pso_demand(e, capture);\n        nx_use_request(e);" in source
with tempfile.TemporaryDirectory() as temp:
    test = Path(temp) / "recent"
    subprocess.run(
        ["gcc", "-std=c11", "-DTOTK_GAME_MKW", "-O2", "-Wall", "-Wextra", "-Werror",
         "-pthread", "-I", str(mkw), str(here / "test_pso_first_use.c"), "-o", str(test)],
        check=True,
    )
    subprocess.run([str(test)], cwd=temp, check=True)
