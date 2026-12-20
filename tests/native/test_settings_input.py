"""Exercise the actual host input policy with a synthetic connected controller."""

from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2] / "backends"
harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>

typedef struct {
    uint64_t buttons;
    int32_t lx, ly, rx, ry, connected;
} RuntimeGamepadState;
static pthread_mutex_t pad_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned cleared;
static void touch_clear_locked(void) { cleared++; }
"""
checks = r"""
static RuntimeGamepadState sample(uint64_t keys, int left, int right) {
    RuntimeGamepadState pad = { .buttons = keys, .lx = left, .ry = right, .connected = 1 };
    observe_game_menu(pad.buttons);
    filter_settings_input(&pad);
    assert(pad.connected);
    return pad;
}
int main(void) {
    totk_ohos_set_screen_mode(1);
    totk_ohos_set_screen_mode(-1);
    assert(totk_ohos_screen_mode() == 1);
    totk_ohos_set_screen_mode(2);
    totk_ohos_set_screen_mode(3);
    assert(totk_ohos_screen_mode() == 2);
    totk_ohos_set_screen_mode(0);
    assert(totk_ohos_screen_mode() == 0);
    assert(sample(OTHER, 12, 4).buttons == OTHER && !totk_ohos_menu_event());
    assert(sample(MENU, 0, 0).buttons == MENU);
    unsigned menu = totk_ohos_menu_event();
    assert((menu & 1) && sample(MENU, -8000, 0).lx == -8000);
    assert(totk_ohos_menu_event() == menu);
    totk_ohos_settings_open(1);
    totk_ohos_settings_open(1);
    assert(cleared == 1 && !sample(MENU, 4, 0).buttons);
    assert(!sample(0, 12, 42).lx);
    RuntimeGamepadState p = sample(2, -20300, 9000);
    assert(!p.buttons && !p.lx && !p.ry);
    assert(totk_ohos_menu_event() != menu && !(totk_ohos_menu_event() & 1));
    totk_ohos_settings_open(0);
    assert(cleared == 2);
    p = sample(2 | 8, -30000, 1234);
    assert(p.buttons == 8 && !p.lx && p.ry == 1234);
    p = sample(0, 0, 32000);
    assert(!p.buttons && p.ry == 32000);
    p = sample(2, 32000, -20000);
    assert(p.buttons == 2 && p.lx == 32000 && p.ry == -20000);
    sample(0, 0, 0);
    sample(MENU, 0, 0);
    assert((totk_ohos_menu_event() & 1) && totk_ohos_menu_event() != menu);
    return 0;
}
"""

with tempfile.TemporaryDirectory() as tmp:
    here = Path(tmp)
    for title in ["LZA", "OOT", "MKW", "SW5", "KSA", "NativeGames-harmonyos"]:
        host = root / title / "native-harmonyos/ohos"
        src = (host / "frontend_ohos.c").read_text("utf8")
        policy = src[src.index("static _Atomic int nx_screen;") : src.index("static RuntimeGamepadState pad;")]
        start = src.index("void totk_ohos_settings_open(")
        policy += src[start : src.index("\n}", start) + 2]
        assert "observe_game_menu(out->buttons);\n    filter_settings_input(out);" in src
        assert (host / "totk_napi.c").read_text("utf8").count('"setSettingsOpen", NULL, SetSettingsOpen,') == 1
        a, b = (4, 1024) if title == "LZA" else (1024, 4)
        (here / "case.c").write_text(harness + policy + checks, "utf8")
        subprocess.run(
            [
                "gcc",
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-DMENU={a}",
                f"-DOTHER={b}",
                "-pthread",
                "case.c",
                "-o",
                "check",
            ],
            cwd=here,
            check=True,
        )
        subprocess.run([str(here / "check")], cwd=here, check=True)
print("All six menu signals, held buttons, stick release and display changes passed.")
