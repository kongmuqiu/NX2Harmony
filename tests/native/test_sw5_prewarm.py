"""Check demand and cache-resume policy without a GPU or game material."""
from pathlib import Path
import subprocess
import tempfile

folder = Path(__file__).resolve().parents[2] / "backends/SW5/native-harmonyos"
draw = (folder / "overlay/android/gfx/vk_draw.c").read_text("utf8")
napi = (folder / "ohos/totk_napi.c").read_text("utf8")
assert 'setenv("TOTK_VK_REC_THREADS", "0", 0);' in napi


def section(start, stop):
    i = draw.index(start, draw.index("void vk_pipeline_prewarm(void)"))
    return draw[i:draw.index(stop, i)]


mode = section("    int local = mode", "    const char *collect")
policy = section("    int refresh_handles =", "    if (records && (refresh_handles")
skip = section("            if (!refresh_handles &&", "            pso_record *r")
assert "refresh_handles || g_pw_total > g_pw_completed" in draw
assert "compile_threads() > 0 && !g_ohos_wait_for_pso" in draw
assert "pipe_pending(s) && (g_ohos_wait_for_pso ||" in draw
source = (
    r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>

static int first_use(const char *mode) {
    int g_ohos_wait_for_pso = 0;
"""
    + mode
    + r"""
    (void)local;
    return g_ohos_wait_for_pso;
}

static unsigned queued(int automatic, uint32_t g_pw_total, unsigned g_pw_completed,
                       const uint8_t *g_pw_done) {
    unsigned count = 0;
    (void)automatic;
    (void)g_pw_completed;
"""
    + policy
    + r"""
    for (unsigned i = 0; i < g_pw_total; ++i) {
"""
    + skip
    + r"""
        count++;
    }
    return count;
}

int main(void) {
    uint8_t done[65];
    memset(done, 0xff, sizeof done);
    assert(first_use("complete"));
#ifdef TOTK_GAME_SW5
    assert(first_use("off") && first_use(NULL));
#else
    assert(!first_use("off") && !first_use(NULL));
#endif
    assert(!queued(0, 181, 181, done));
    assert(!queued(1, 513, 513, done));
    assert(!queued(1, 0, 0, done));
#ifdef TOTK_GAME_SW5
    assert(first_use("warm"));
    assert(queued(1, 181, 181, done) == 181);
    assert(queued(1, 512, 512, done) == 512);
#else
    assert(!first_use("warm"));
    assert(!queued(1, 181, 181, done));
#endif
    done[1] &= 0xfe;
    assert(queued(0, 181, 180, done) == 1);
    assert(queued(1, 513, 512, done) == 1);
    memset(done, 0, sizeof done);
    assert(queued(1, 181, 0, done) == 181);
    return 0;
}
"""
)
with tempfile.TemporaryDirectory() as temp:
    path = Path(temp)
    (path / "test.c").write_text(source, encoding="utf8")
    for flags in ([], ["-DTOTK_GAME_SW5=1"]):
        subprocess.run(
            ["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", *flags, str(path / "test.c"), "-o", str(path / "test")],
            check=True,
        )
        subprocess.run([str(path / "test")], check=True)
print("SW5 warm and complete modes, explicit lists and handle restoration passed.")
