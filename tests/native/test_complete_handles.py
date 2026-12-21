"""Check local pipeline recreation against each deployed scheduling policy."""

from pathlib import Path
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parents[1] / "backends"
for game, limit, warm in [
    ("OOT", 2048, False),
    ("LZA", 768, False),
    ("KSA", 768, True),
    ("NativeGames-harmonyos", 1024, True),
]:
    draw = (root / game / "native-harmonyos/overlay/android/gfx/vk_draw.c").read_text(
        "utf8"
    )
    start = draw.index("void vk_pipeline_prewarm(")
    i = draw.index("    int refresh_handles =", start)
    j = draw.index("    if (records && (refresh_handles", i)
    policy = draw[i:j]
    start_report = draw.index("    if (!r && e->list_index && g_pw_head &&")
    end_report = draw.index("pso_complete(e, r, dt);", start_report) + len(
        "pso_complete(e, r, dt);"
    )
    report = draw[start_report:end_report]
    assert "int automatic = local && !path &&" in draw[start:i]
    assert f"const uint32_t budget = {limit}u;" in draw[start:i]
    assert (
        "if (!refresh_handles && (g_pw_done[i/8] >> (i%8) & 1)) continue;" in draw[j:]
    )
    assert "e->list_index = i+1;" in draw[j:]
    check = (
        r"""
#include <assert.h>
#include <stdint.h>
typedef struct { uint32_t list_index; } pipe_ent;
static uint64_t g_pw_ns;
static uint8_t g_pw_done[2] = {0x80, 1};
static unsigned calls;
static void pso_complete(pipe_ent *e, int r, uint64_t dt) {
    (void)e; (void)r; (void)dt;
    calls++;
}
static void publish(pipe_ent *e, int r, uint64_t dt, int g_pw_head) {
"""
        + report
        + r"""
}
static int refresh(int automatic,int g_ohos_wait_for_pso,unsigned g_pw_completed,unsigned g_pw_total) {
    (void)g_ohos_wait_for_pso;
"""
        + policy
        + r"""
    return refresh_handles;
}
int main(void) {
    pipe_ent a = {8}, b = {9}, cold = {10}, unlisted = {0};
    publish(&a, 0, 50, 1);
    publish(&b, 0, 20, 1);
    assert(g_pw_ns == 70 && !calls);
    publish(&b, 1, 10, 1); /* error */
    publish(&b, 0, 10, 0); /* queue drained */
    publish(&cold, 0, 10, 1);
    publish(&unlisted, 0, 10, 1);
    assert(calls == 4 && g_pw_ns == 70);
    assert(g_pw_done[0] == 0x80 && g_pw_done[1] == 1);
    assert(refresh(1,1,LIMIT,LIMIT) && refresh(1,1,1,LIMIT));
    assert(!refresh(1,1,1,LIMIT+1) && !refresh(0,1,1,LIMIT));
    assert(refresh(1,0,1,LIMIT)==ALSO_WARM && !refresh(1,1,0,LIMIT));
    assert(!refresh(0,0,1,LIMIT) && !refresh(1,0,1,LIMIT+1));
    assert(!refresh(1,1,1,0) && refresh(1,1,368,368));
#if LIMIT >= 1210
    assert(refresh(1,1,1210,1210) && !refresh(0,1,1,1210));
    assert(!refresh(1,0,1,1210) && !refresh(1,1,0,1210));
#endif
    return 0;
}
"""
    )
    with tempfile.TemporaryDirectory() as temp:
        (Path(temp) / "policy.c").write_text(check, "utf-8")
        subprocess.run(
            [
                "gcc",
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-DLIMIT={limit}",
                f"-DALSO_WARM={int(warm)}",
                "policy.c",
                "-o",
                "policy",
            ],
            cwd=temp,
            check=True,
        )
        subprocess.run([str(Path(temp) / "policy")], cwd=temp, check=True)
print(
    "Ocarina complete-mode handle rebuild: restored, cold, explicit and budget checks passed."
)
print(
    "Z-A complete-mode handle rebuild: restored, cold, explicit and budget checks passed."
)
print(
    "Kirby and Tears of the Kingdom: local and complete warm-up limits and explicit lists passed."
)
